/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <thread>
#include <utility>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/flags.h>
#include <rex/ui/presenter.h>
#include <rex/ui/window.h>

#if REX_PLATFORM_WIN32
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#endif

#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_upscale.h>
#endif

REXCVAR_DEFINE_BOOL(guest_frame_stats_presented, true, "UI/Presenter",
                    "FPS counters count the guest frames taken for painting (presented), not every "
                    "guest output (false = every output, also those replaced before a paint)");
REXCVAR_DEFINE_BOOL(guest_frame_rate_bounded, true, "UI/Presenter",
                    "FPS counters: a burst of frames after a stall can't read as more frames per "
                    "second than came in the last second (false = the frame intervals alone)");
REXCVAR_DEFINE_INT32(ui_tick_rate_hz, 60, "UI/Presenter",
                     "Non-Windows: at most this many UI-thread paints per second while UI drawers "
                     "keep requesting repaints (0 = unlimited, the old behaviour)");
REXCVAR_DEFINE_BOOL(dxgi_ui_tick_timer, false, "UI/Presenter",
                    "Drive UI ticks from a high-resolution timer at the display refresh rate "
                    "instead of IDXGIOutput::WaitForVBlank (which Wine emulates by polling)");
REXCVAR_DEFINE_BOOL(dxgi_ui_tick_limit, true, "UI/Presenter",
                    "Keep DXGI vertical-blank UI ticks at least 90% of a refresh period apart "
                    "(Wine returns from WaitForVBlank early)");

REXCVAR_DEFINE_BOOL(host_present_from_non_ui_thread, true, "UI/Presenter",
                    "Allow presentation from non-UI thread");

REXCVAR_DEFINE_BOOL(presenter_strict_guest_output_backpressure, false, "UI/Presenter",
                    "Block guest output when it would replace an unpresented frame in the "
                    "presenter mailbox")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(presenter_strict_guest_output_backpressure_timeout_ms, 100, "UI/Presenter",
                     "Maximum time strict guest output backpressure may wait before allowing a "
                     "mailbox frame replacement")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(presenter_present_cadence_log, false, "UI/Presenter",
                    "Log guest present cadence statistics every 600 swaps: average/max "
                    "swap-to-swap interval, standard deviation, and frame-to-frame jitter "
                    "(mean absolute successive difference). Attributes perceived judder to "
                    "irregular present timing versus low frame rate.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(present_letterbox, true, "UI/Presenter",
                    "Enable letterboxing for non-native aspect ratios");

REXCVAR_DEFINE_INT32(present_safe_area_x, 100, "UI/Presenter",
                     "Horizontal safe area percentage (0-100)")
    .range(0, 100);

REXCVAR_DEFINE_INT32(present_safe_area_y, 100, "UI/Presenter",
                     "Vertical safe area percentage (0-100)")
    .range(0, 100);

#if defined(REX_HAS_FIDELITYFX_SDK)
REXCVAR_DEFINE_STRING(present_effect, "bilinear", "UI/Presenter",
                      "Guest output effect: bilinear, cas, fsr, fsr2, fsr3")
    .allowed({"bilinear", "cas", "fsr", "fsr2", "fsr3"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_DOUBLE(present_cas_additional_sharpness,
                      rex::ui::Presenter::GuestOutputPaintConfig::kCasAdditionalSharpnessDefault,
                      "UI/Presenter", "Additional CAS sharpness in [0, 1]")
    .range(rex::ui::Presenter::GuestOutputPaintConfig::kCasAdditionalSharpnessMin,
           rex::ui::Presenter::GuestOutputPaintConfig::kCasAdditionalSharpnessMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(present_fsr_max_upsampling_passes,
                     rex::ui::Presenter::GuestOutputPaintConfig::kFsrMaxUpscalingPassesMax,
                     "UI/Presenter", "Maximum chained FSR EASU passes")
    .range(1, int32_t(rex::ui::Presenter::GuestOutputPaintConfig::kFsrMaxUpscalingPassesMax))
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_DOUBLE(present_fsr_sharpness_reduction,
                      rex::ui::Presenter::GuestOutputPaintConfig::kFsrSharpnessReductionDefault,
                      "UI/Presenter", "FSR RCAS sharpness reduction in stops")
    .range(rex::ui::Presenter::GuestOutputPaintConfig::kFsrSharpnessReductionMin,
           rex::ui::Presenter::GuestOutputPaintConfig::kFsrSharpnessReductionMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(
    present_fsr_quality_mode, "auto", "UI/Presenter",
    "Temporal FSR quality mode: auto, nativeaa, quality, balanced, performance, ultra_performance")
    .allowed({"auto", "nativeaa", "quality", "balanced", "performance", "ultra_performance"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
#else
REXCVAR_DEFINE_STRING(present_effect, "bilinear", "UI/Presenter", "Guest output effect: bilinear")
    .allowed({"bilinear"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
#endif

REXCVAR_DEFINE_BOOL(present_dither, false, "UI/Presenter",
                    "Enable output dithering in the final present pass")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(present_allow_overscan_cutoff, false, "UI/Presenter",
                    "Allow overscan cutoff based on safe area settings")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(present_cadence_log, false, "UI",
                    "Log how many presents (display refreshes, with FIFO) each new guest frame "
                    "stayed on screen, every 600 new frames: all 2s on a 120 Hz display at 60 FPS "
                    "is even pacing, a mix of 1s and 3s is the judder")
    .lifecycle(rex::cvar::Lifecycle::kHotReload)
    .debug_only();
// Set when a paint acquired a new guest frame (present_cadence_log).
static std::atomic<bool> g_cadence_new_guest_frame{false};

REXCVAR_DEFINE_BOOL(presenter_paint_cadence_log, false, "UI/Presenter",
                    "Log the intervals between host presents that took a new guest output, every "
                    "600 presents: average/max interval, standard deviation and frame-to-frame "
                    "jitter (mean absolute successive difference). Unlike presenter_present_cadence_log, "
                    "which measures guest output refreshes, this is when the frames actually go to "
                    "the swapchain, including a deferred (interpolated) exact frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
// Set when a paint acquired a new guest output (presenter_paint_cadence_log).
static std::atomic<bool> g_paint_acquired_new_output{false};

REXCVAR_DEFINE_BOOL(present_frame_pacing, true, "UI",
                    "Even frame pacing on displays faster than the game (e.g. 60 FPS on 120 Hz with "
                    "FIFO presentation): a new guest frame replaces the shown one only after that "
                    "has been up for its whole share of refreshes, so every frame stays on screen "
                    "the same number of refreshes, like an external 60 FPS limiter")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(present_variable_refresh, false, "UI",
                    "For G-Sync / FreeSync / VRR displays: present only when the game has a new "
                    "frame, at the moment it is ready, so the display refreshes with the game. Off: "
                    "a fixed refresh rate, each frame held for its share of refreshes "
                    "(present_frame_pacing)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
// When the shown guest frame was acquired (steady clock, ns; 0 = none yet).
static std::atomic<int64_t> g_shown_frame_since_ns{0};
static std::atomic<bool> g_presents_every_refresh{false};
// Guest outputs per guest frame (SetGuestOutputsPerFrame): 2 with frame interpolation.
static std::atomic<uint32_t> g_outputs_per_frame{1};

// The display's refresh period in microseconds from the desktop compositor (Windows), 0 if unknown.
static double DisplayRefreshPeriodUs() {
#if REX_PLATFORM_WIN32
  DWM_TIMING_INFO info = {};
  info.cbSize = sizeof(info);
  LARGE_INTEGER frequency;
  if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &info)) && info.qpcRefreshPeriod &&
      QueryPerformanceFrequency(&frequency) && frequency.QuadPart) {
    return double(info.qpcRefreshPeriod) * 1e6 / double(frequency.QuadPart);
  }
#endif
  return 0.0;
}

// How long the shown guest frame must stay up before a new one may replace it (0 = no pacing):
// on a display at a whole multiple of 60 Hz, N refreshes per frame, minus half a refresh of
// tolerance so a frame that is on time is never held one refresh too long.
static int64_t PacingHoldNs() {
  if (!REXCVAR_GET(present_frame_pacing) || REXCVAR_GET(present_variable_refresh)) {
    return 0;
  }
  // Only where presents go out once per refresh (borderless / windowed through the compositor);
  // exclusive fullscreen presents when a frame arrives. (No settings-registry reads here: this
  // runs in the paint path, and a setting's change callback may wait on the presenter.)
  if (!g_presents_every_refresh.load(std::memory_order_relaxed)) {
    return 0;
  }
  static double period_us = 0.0;
  static auto last_query = std::chrono::steady_clock::time_point();
  const auto now = std::chrono::steady_clock::now();
  if (now - last_query > std::chrono::seconds(1)) {  // the compositor's period changes rarely
    period_us = DisplayRefreshPeriodUs();
    last_query = now;
  }
  if (period_us < 2500.0 || period_us > 12000.0) {
    return 0;
  }
  // The guest frame period: 60 Hz as on the console, or the frame rate chosen in the options
  // (video_mode_refresh_rate, or guest_vblank_rate_hz; both can change while the game runs).
  const double vblank_rate = REXCVAR_GET(guest_vblank_rate_hz);
  const double rate = vblank_rate > 0.0 ? vblank_rate : REXCVAR_GET(video_mode_refresh_rate);
  const double guest_period_us =
      (std::abs(rate - 60.0) < 0.5 ? 16683.0 : 1.0e6 / std::clamp(rate, 24.0, 360.0)) /
      double(std::max<uint32_t>(1, g_outputs_per_frame.load(std::memory_order_relaxed)));
  const double n = std::round(guest_period_us / period_us);
  if (n < 2.0 || std::abs(n * period_us - guest_period_us) > 0.03 * guest_period_us) {
    return 0;
  }
  return int64_t((n - 0.5) * period_us * 1000.0);
}

namespace {
using GuestOutputPaintConfig = rex::ui::Presenter::GuestOutputPaintConfig;


GuestOutputPaintConfig::Effect ParsePresentEffect(const std::string& effect_name) {
  std::string lowered = effect_name;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
#if defined(REX_HAS_FIDELITYFX_SDK)
  if (lowered == "cas") {
    return GuestOutputPaintConfig::Effect::kCas;
  }
  if (lowered == "fsr") {
    return GuestOutputPaintConfig::Effect::kFsr;
  }
  if (lowered == "fsr2") {
    return GuestOutputPaintConfig::Effect::kFsr2;
  }
  if (lowered == "fsr3") {
    return GuestOutputPaintConfig::Effect::kFsr3;
  }
#endif
  return GuestOutputPaintConfig::Effect::kBilinear;
}

#if defined(REX_HAS_FIDELITYFX_SDK)
bool IsTemporalFsrCompatibilityEffect(GuestOutputPaintConfig::Effect effect) {
  return effect == GuestOutputPaintConfig::Effect::kFsr2 ||
         effect == GuestOutputPaintConfig::Effect::kFsr3;
}

GuestOutputPaintConfig::FsrQualityMode ParsePresentFsrQualityMode(const std::string& mode_name) {
  std::string lowered = mode_name;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
    c = static_cast<unsigned char>(std::tolower(c));
    return c == '-' ? '_' : char(c);
  });
  if (lowered == "nativeaa" || lowered == "native_aa" || lowered == "native") {
    return GuestOutputPaintConfig::FsrQualityMode::kNativeAa;
  }
  if (lowered == "quality") {
    return GuestOutputPaintConfig::FsrQualityMode::kQuality;
  }
  if (lowered == "balanced") {
    return GuestOutputPaintConfig::FsrQualityMode::kBalanced;
  }
  if (lowered == "performance") {
    return GuestOutputPaintConfig::FsrQualityMode::kPerformance;
  }
  if (lowered == "ultra_performance" || lowered == "ultra") {
    return GuestOutputPaintConfig::FsrQualityMode::kUltraPerformance;
  }
  return GuestOutputPaintConfig::FsrQualityMode::kAuto;
}

bool GetFsrQualityModeApiValue(GuestOutputPaintConfig::FsrQualityMode mode,
                               uint32_t& api_mode_out) {
  switch (mode) {
    case GuestOutputPaintConfig::FsrQualityMode::kAuto:
      return false;
    case GuestOutputPaintConfig::FsrQualityMode::kNativeAa:
#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
      api_mode_out = FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
#else
      api_mode_out = 0;
#endif
      return true;
    case GuestOutputPaintConfig::FsrQualityMode::kQuality:
#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
      api_mode_out = FFX_UPSCALE_QUALITY_MODE_QUALITY;
#else
      api_mode_out = 1;
#endif
      return true;
    case GuestOutputPaintConfig::FsrQualityMode::kBalanced:
#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
      api_mode_out = FFX_UPSCALE_QUALITY_MODE_BALANCED;
#else
      api_mode_out = 2;
#endif
      return true;
    case GuestOutputPaintConfig::FsrQualityMode::kPerformance:
#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
      api_mode_out = FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
#else
      api_mode_out = 3;
#endif
      return true;
    case GuestOutputPaintConfig::FsrQualityMode::kUltraPerformance:
#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
      api_mode_out = FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
#else
      api_mode_out = 4;
#endif
      return true;
  }
  return false;
}

float GetFsrQualityModeRatioFallback(GuestOutputPaintConfig::FsrQualityMode mode) {
  switch (mode) {
    case GuestOutputPaintConfig::FsrQualityMode::kNativeAa:
      return 1.0f;
    case GuestOutputPaintConfig::FsrQualityMode::kQuality:
      return 1.5f;
    case GuestOutputPaintConfig::FsrQualityMode::kBalanced:
      return 1.7f;
    case GuestOutputPaintConfig::FsrQualityMode::kPerformance:
      return 2.0f;
    case GuestOutputPaintConfig::FsrQualityMode::kUltraPerformance:
      return 3.0f;
    case GuestOutputPaintConfig::FsrQualityMode::kAuto:
    default:
      return 1.0f;
  }
}

bool QueryTemporalFsrRenderResolutionFromQualityMode(uint32_t display_width,
                                                     uint32_t display_height,
                                                     GuestOutputPaintConfig::FsrQualityMode mode,
                                                     uint32_t& render_width_out,
                                                     uint32_t& render_height_out) {
  uint32_t api_mode = 0;
  if (!GetFsrQualityModeApiValue(mode, api_mode)) {
    return false;
  }

#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
  ffxQueryDescUpscaleGetRenderResolutionFromQualityMode query_desc = {};
  query_desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
  query_desc.header.pNext = nullptr;
  query_desc.displayWidth = display_width;
  query_desc.displayHeight = display_height;
  query_desc.qualityMode = api_mode;
  query_desc.pOutRenderWidth = &render_width_out;
  query_desc.pOutRenderHeight = &render_height_out;
  if (ffxQuery(nullptr, &query_desc.header) == FFX_API_RETURN_OK && render_width_out &&
      render_height_out) {
    return true;
  }
#endif

  float ratio = GetFsrQualityModeRatioFallback(mode);
  render_width_out = std::max(uint32_t(1), uint32_t(float(display_width) / ratio + 0.5f));
  render_height_out = std::max(uint32_t(1), uint32_t(float(display_height) / ratio + 0.5f));
  return true;
}

void LogTemporalFsrCompatibilityPathOnce() {
  static std::atomic<bool> temporal_fsr_compatibility_logged = false;
  if (!temporal_fsr_compatibility_logged.exchange(true)) {
    REXLOG_WARN(
        "present_effect=fsr2/fsr3 uses an experimental temporal upscaler path "
        "with synthesized depth/motion inputs and may fall back to spatial FSR");
  }
}

void LogTemporalFsrQualityModeInputLimitOnce() {
  static std::atomic<bool> temporal_fsr_quality_mode_input_limit_logged = false;
  if (!temporal_fsr_quality_mode_input_limit_logged.exchange(true)) {
    REXLOG_WARN(
        "present_fsr_quality_mode requested a render size larger than the "
        "guest output; using guest output size");
  }
}
#endif  // defined(REX_HAS_FIDELITYFX_SDK)

GuestOutputPaintConfig BuildGuestOutputPaintConfigFromCVar() {
  GuestOutputPaintConfig config;
  GuestOutputPaintConfig::Effect parsed_effect = ParsePresentEffect(REXCVAR_GET(present_effect));
#if defined(REX_HAS_FIDELITYFX_SDK)
  if (IsTemporalFsrCompatibilityEffect(parsed_effect)) {
    LogTemporalFsrCompatibilityPathOnce();
  }
#endif
  config.SetAllowOverscanCutoff(REXCVAR_GET(present_allow_overscan_cutoff));
  config.SetEffect(parsed_effect);
#if defined(REX_HAS_FIDELITYFX_SDK)
  config.SetCasAdditionalSharpness(float(REXCVAR_GET(present_cas_additional_sharpness)));
  config.SetFsrMaxUpsamplingPasses(
      uint32_t(std::max(int32_t(1), REXCVAR_GET(present_fsr_max_upsampling_passes))));
  config.SetFsrSharpnessReduction(float(REXCVAR_GET(present_fsr_sharpness_reduction)));
  config.SetFsrQualityMode(ParsePresentFsrQualityMode(REXCVAR_GET(present_fsr_quality_mode)));
#endif
  config.SetDither(REXCVAR_GET(present_dither));
  return config;
}

}  // namespace

namespace rex {
namespace ui {

void SetPresentsEveryRefresh(bool every_refresh) {
  g_presents_every_refresh.store(every_refresh, std::memory_order_relaxed);
}

void Presenter::FatalErrorHostGpuLossCallback([[maybe_unused]] bool is_responsible,
                                              [[maybe_unused]] bool statically_from_ui_thread) {
  rex::FatalError("Graphics device lost (probably due to an internal error)");
}

Presenter::~Presenter() {
  // No intrusive lifetime management must be performed from UI drawers - defer
  // it if needed.
  assert_false(is_executing_ui_drawers_);

  StopPresentDelayThread();

#if REX_PLATFORM_WIN32
  if (dxgi_ui_tick_thread_.joinable()) {
    {
      std::scoped_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
      dxgi_ui_tick_thread_shutdown_ = true;
    }
    dxgi_ui_tick_control_condition_.notify_all();
    dxgi_ui_tick_thread_.join();
  }
#endif  // XE_PLATFORM

  if (window_) {
    Window* old_window = window_;
    // Null the pointer to prevent an infinite loop between SetPresenter and
    // SetWindowSurfaceFromUIThread calling each other.
    window_ = nullptr;
    old_window->SetPresenter(nullptr);
  }
}

void Presenter::SetWindowSurfaceFromUIThread(Window* new_window, Surface* new_surface) {
  // No intrusive lifetime management must be performed from UI drawers - defer
  // it if needed.
  assert_false(is_executing_ui_drawers_);

  // There can't be a valid surface pointer without a window, as a surface is
  // created and owned by the window.
  assert_false(new_surface && !new_window);

  if (window_ == new_window && (!window_ || surface_ == new_surface)) {
    // Nothing has changed (or a recursive SetWindowSurfaceFromUIThread >
    // SetPresenter > SetWindowSurfaceFromUIThread call).
    return;
  }

  // Disconnect from the current surface.
  if (surface_) {
    // Take ownership of painting, and also stop accepting paint requests from
    // the guest output thread - the window (which is required for making them)
    // may be going away, and there will be a forced paint when the connection
    // becomes available.
    SetPaintModeFromUIThread(PaintMode::kNone);
    DisconnectPaintingFromSurfaceFromUIThread(
        SurfacePaintConnectionState::kUnconnectedRetryAtStateChange);
    surface_ = nullptr;
    UpdateSurfaceMonitorFromUIThread(true);
  }

  if (window_ != new_window) {
    // The window pointer may be accessed by the guest output thread if painting
    // is possible (or was possible, but the paint attempt has resulted in the
    // implementation reporting that the connection has become outdated).
    // However, a painting connection is currently not established at all, so
    // it's safe to modify the window pointer here.

    // Detach from the old window if attaching to a different one or just
    // detaching. SetPresenter for the new window might have been called without
    // it having been called with nullptr for the old window.
    if (window_) {
      Window* old_window = window_;
      // Null the pointer to prevent an infinite loop between SetPresenter and
      // SetWindowSurfaceFromUIThread calling each other.
      window_ = nullptr;
      old_window->SetPresenter(nullptr);
    }

    // Attach to the new one.
    // This function is called from SetPresenter - don't need to notify the
    // window of this, as it itself has triggered this.
    window_ = new_window;
  }

  if (new_surface) {
    assert_true(paint_mode_ == PaintMode::kNone);
    surface_ = new_surface;
    UpdateSurfaceMonitorFromUIThread(true);
    assert_true(surface_paint_connection_state_ ==
                SurfacePaintConnectionState::kUnconnectedRetryAtStateChange);
    bool request_repaint;
    UpdateSurfacePaintConnectionFromUIThread(&request_repaint, true);
    // Request to paint as soon as possible in the UI thread if connected
    // successfully.
    if (request_repaint) {
      RequestPaintOrConnectionRecoveryViaWindow(true);
    }
  }
}

void Presenter::OnSurfaceMonitorUpdateFromUIThread(bool old_monitor_potentially_disconnected) {
  // No intrusive lifetime management must be performed from UI drawers - defer
  // it if needed.
  assert_false(is_executing_ui_drawers_);

  if (!surface_) {
    return;
  }

  UpdateSurfaceMonitorFromUIThread(old_monitor_potentially_disconnected);
}

void Presenter::OnSurfaceResizeFromUIThread() {
  // No intrusive lifetime management must be performed from UI drawers - defer
  // it if needed.
  assert_false(is_executing_ui_drawers_);

  if (!surface_) {
    return;
  }

  // Let the UI thread take ownership of painting (so the connection can be
  // updated) in a smooth way - downgrade to kUIThreadOnRequest rather than
  // kNone, because a forced repaint may not be necessary if, for example, the
  // size internally turns out to be the same after the update, and in this case
  // the current image may be kept - but the new one must not be missed either
  // if it becomes available during the resize.
  if (paint_mode_ == PaintMode::kGuestOutputThreadImmediately) {
    SetPaintModeFromUIThread(PaintMode::kUIThreadOnRequest);
  }

  bool request_repaint;
  UpdateSurfacePaintConnectionFromUIThread(&request_repaint, true);

  // Request to repaint as soon as possible in the UI thread if needed. Active
  // UI drawers need a repaint after every resize even if the connection reports
  // unchanged, because UI-only presentation has no guest frame to kick it.
  if (request_repaint || !ui_drawers_.empty()) {
    RequestPaintOrConnectionRecoveryViaWindow(true);
  }
}

void Presenter::ReconnectSurfaceFromUIThread() {
  assert_false(is_executing_ui_drawers_);
  if (!surface_) {
    return;
  }
  if (paint_mode_ == PaintMode::kGuestOutputThreadImmediately) {
    SetPaintModeFromUIThread(PaintMode::kUIThreadOnRequest);
  }
  DisconnectPaintingFromSurfaceFromUIThread(
      SurfacePaintConnectionState::kUnconnectedRetryAtStateChange);
  bool request_repaint;
  UpdateSurfacePaintConnectionFromUIThread(&request_repaint, true);
  RequestPaintOrConnectionRecoveryViaWindow(true);
}

void Presenter::PaintFromUIThread(bool force_paint) {
  // If there is no surface, this will be a no-op, nothing outdated, nothing to
  // paint. However, an explicit monitor check is needed because UI framerate
  // limiting may be tied to signals from the OS for the monitor - but painting
  // may still occur, for instance, if drawing to a composition surface in the
  // OS (which will still be live even if the window goes outside any monitor).
  // But a surface check still won't cause harm, for simplicity.
  if (!InSurfaceOnMonitorFromUIThread()) {
    return;
  }

  // Defer changes to the paint mode as well as window paint requests, and do
  // them in this function so they're consistent with the assumptions made here.
  assert_false(is_in_ui_thread_paint_);
  is_in_ui_thread_paint_ = true;
  request_guest_output_paint_after_current_ui_thread_paint_ = false;
  request_ui_paint_after_current_ui_thread_paint_ = false;

  // Actualize the connection if the UI needs to be drawn if there was some
  // explicit paint request (the guest output has been refreshed, and the guest
  // output thread was asked not to present directly due as the UI needs to be
  // drawn, or some surface state change has happened so the guest output needs
  // to be displayed as soon as possible without waiting for the guest to
  // refresh it, or the guest output thread has been notified that the
  // connection has become outdated and has requested the UI thread to
  // reconnect).
  bool draw_ui = !ui_drawers_.empty();
  bool do_paint = force_paint || draw_ui;
  // Reset ui_thread_paint_requested_ unconditionally also, regardless of
  // whether the UI needs to be drawn - the flag may be set to try reconnecting,
  // for example.
  if (ui_thread_paint_requested_.exchange(false, std::memory_order_relaxed)) {
    do_paint = true;
  }
  PaintResult paint_result = PaintResult::kNotPresented;
  bool request_repaint_at_tick = false;
  bool request_repaint_immediately = false;
  if (do_paint) {
    // Take ownership of painting if it's currently owned by the guest output
    // thread (downgrade from kGuestOutputThreadImmediately to
    // kUIThreadOnRequest - not to kNone so if during this paint a new guest
    // output frame is generated, the notification will still be sent to the UI
    // thread rather than dropped, so the frame won't be skipped). This is
    // needed to be able not only to paint, but also to try to recover from an
    // outdated surface.
    if (paint_mode_ == PaintMode::kGuestOutputThreadImmediately) {
      SetPaintModeFromUIThread(PaintMode::kUIThreadOnRequest);
    }
    // Try to recover from the connection becoming outdated in the previous
    // paint.
    if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedOutdated) {
      UpdateSurfacePaintConnectionFromUIThread(nullptr, false);
    }
    // If still paintable or recovered successfully, paint.
    if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable) {
      // The paint mode might have been set to kNone when the connection was
      // marked as outdated last time. Or, if wasn't reconnecting, there was
      // some other incorrect situation that caused the paint mode to be set to
      // kNone for an active connection. Make sure that the current paint mode
      // is consistent with painting from the UI thread.
      SetPaintModeFromUIThread(PaintMode::kUIThreadOnRequest);

      // Limit the frame rate of the UI, usually to the monitor refresh rate,
      // in a way so that the UI won't be stealing all the remaining GPU
      // resources if it's repainted continuously, and the window system itself
      // doesn't limit the frame rate.
      WaitForUITickFromUIThread();

      paint_result = PaintAndPresent(draw_ui);
      if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedOutdated) {
        // Request another PaintFromUIThread which will try to recover from the
        // outdated connection in the next frame (not immediately, so the
        // windowing system has some time to prepare what may be required to
        // recover from it, such as to send a resize event).
        request_repaint_immediately = true;
      }
    }
    // If can't paint anymore, notify the paint mode refresh below (which is not
    // guaranteed to have access to have ownership of painting as it's taken
    // here only conditionally, thus can't know whether the connection is
    // actually in a paintable state).
    if (surface_paint_connection_state_ != SurfacePaintConnectionState::kConnectedPaintable) {
      SetPaintModeFromUIThread(PaintMode::kNone);
    }
  }

  // Transfer the ownership of painting back to the guest output thread if it
  // was taken or if needed for any reason (however, it's taken conditionally -
  // no guarantees that the actual connection state is accessible here, so only
  // checking whether the mode is not kNone currently, not the connection
  // state), and overall synchronize the state taking into account both what has
  // been done in this function and what could have been done by the UI drawer
  // callbacks.
  if (paint_mode_ != PaintMode::kNone) {
    SetPaintModeFromUIThread(GetDesiredPaintModeFromUIThread(true));
  }
  is_in_ui_thread_paint_ = false;

  // Check if the device has been lost. There's no point in requesting repaint
  // if it has happened anyway, it won't be possible to satisfy such request
  // with the current Presenter.
  if (paint_result == PaintResult::kGpuLostExternally ||
      paint_result == PaintResult::kGpuLostResponsible) {
    if (host_gpu_loss_callback_) {
      host_gpu_loss_callback_(paint_result == PaintResult::kGpuLostResponsible, true);
    }
    // The loss callback might have destroyed the presenter, must not do
    // anything with `this` anymore.
    return;
  }

  // Request refresh if needed.
  // Can't check the exact paintability as the connection state may currently
  // be owned by the guest output thread, so check conservatively via
  // paint_mode_.
  if (paint_mode_ != PaintMode::kNone) {
    // Immediately paint the guest output if requested explicitly or if the UI
    // has hidden itself.
    if (request_guest_output_paint_after_current_ui_thread_paint_ ||
        (draw_ui && ui_drawers_.empty())) {
      request_repaint_immediately = true;
    }
    if (request_ui_paint_after_current_ui_thread_paint_ && !ui_drawers_.empty()) {
      request_repaint_at_tick = true;
    }
  }
  if (request_repaint_at_tick || request_repaint_immediately) {
    RequestPaintOrConnectionRecoveryViaWindow(request_repaint_immediately);
  }
}

bool Presenter::RefreshGuestOutput(
    uint32_t frontbuffer_width, uint32_t frontbuffer_height, uint32_t display_aspect_ratio_x,
    uint32_t display_aspect_ratio_y,
    std::function<bool(GuestOutputRefreshContext& context)> refresher,
    std::chrono::steady_clock::time_point present_not_before, bool hold_output) {
  const bool is_held = hold_output && SupportsHeldGuestOutput();
  const uint32_t output_index = is_held ? kGuestOutputHeldIndex : guest_output_mailbox_writable_;
  GuestOutputProperties& writable_properties = guest_output_properties_[output_index];
  writable_properties.frontbuffer_width = frontbuffer_width;
  writable_properties.frontbuffer_height = frontbuffer_height;
  writable_properties.display_aspect_ratio_x = display_aspect_ratio_x;
  writable_properties.display_aspect_ratio_y = display_aspect_ratio_y;
  writable_properties.is_8bpc = false;
  bool is_active = writable_properties.IsActive();
  if (is_held && !is_active) {
    return false;
  }
  if (is_active) {
    if (is_held) {
      // Wait for the previous held output to have been painted (normally it was: half a guest
      // frame after the previous frame's in-between present).
      std::unique_lock<std::mutex> delay_lock(present_delay_mutex_);
      guest_output_held_condition_.wait_for(delay_lock, std::chrono::milliseconds(20),
                                            [this] {
                                              return present_delay_shutdown_ ||
                                                     !guest_output_held_valid_;
                                            });
    }
    if (!RefreshGuestOutputImpl(output_index, frontbuffer_width, frontbuffer_height, refresher,
                                writable_properties.is_8bpc)) {
      // If failed to refresh, don't send the currently writable image to the
      // mailbox as it may be in an undefined state. Don't disable the guest
      // output either though because the failure may be something transient.
      return false;
    }
    guest_output_active_last_refresh_ = true;
    last_guest_refresh_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count(),
                                 std::memory_order_relaxed);
    // Present-cadence telemetry: the interval between guest output refreshes
    // is the cadence the host presents at (painting is triggered per
    // refresh), which VRR displays turn directly into perceived smoothness.
    // jitter = mean absolute successive frame-to-frame difference, the
    // judder-relevant metric; sd and max catch slow drift and hitches.
    if (REXCVAR_GET(presenter_present_cadence_log)) {
      static std::chrono::steady_clock::time_point s_cad_prev{};
      static double s_cad_sum = 0, s_cad_sumsq = 0, s_cad_max = 0;
      static double s_cad_jitter_sum = 0, s_cad_last = 0;
      static uint32_t s_cad_n = 0;
      const auto cad_now = std::chrono::steady_clock::now();
      if (s_cad_prev.time_since_epoch().count() != 0) {
        const double ms =
            std::chrono::duration<double, std::milli>(cad_now - s_cad_prev).count();
        s_cad_sum += ms;
        s_cad_sumsq += ms * ms;
        s_cad_max = std::max(s_cad_max, ms);
        if (s_cad_n != 0) {
          s_cad_jitter_sum += std::abs(ms - s_cad_last);
        }
        s_cad_last = ms;
        if (++s_cad_n >= 600) {
          const double avg = s_cad_sum / s_cad_n;
          const double var = std::max(0.0, s_cad_sumsq / s_cad_n - avg * avg);
          REXLOG_INFO(
              "present-cadence: avg={:.2f}ms sd={:.2f} jitter={:.3f} max={:.2f} "
              "(600 swaps)",
              avg, std::sqrt(var), s_cad_jitter_sum / (s_cad_n - 1), s_cad_max);
          s_cad_sum = s_cad_sumsq = s_cad_max = s_cad_jitter_sum = s_cad_last = 0;
          s_cad_n = 0;
        }
      }
      s_cad_prev = cad_now;
    }
    if (GuestFrameStatsEnabled()) {
      std::lock_guard<std::mutex> stats_lock(guest_frame_stats_mutex_);
      if (!REXCVAR_GET(guest_frame_stats_presented)) {
        RecordGuestFrameLocked();
      }
      guest_frame_last_wait_us_ =
          guest_frame_wait_accumulator_us_.exchange(0, std::memory_order_relaxed);
    }
  } else {
    // Request presenting a blank image if there was a true image previously,
    // but not now.
    if (!guest_output_active_last_refresh_) {
      return false;
    }
    guest_output_active_last_refresh_ = false;
  }

  if (is_held) {
    // Kept in the held slot; PresentDelayThread paints it when ScheduleHeldGuestOutput says so.
    std::lock_guard<std::mutex> delay_lock(present_delay_mutex_);
    guest_output_held_valid_ = true;
    guest_output_held_due_set_ = false;
    return true;
  }

  const bool interpolating = g_outputs_per_frame.load(std::memory_order_relaxed) > 1;
  if (REXCVAR_GET(presenter_strict_guest_output_backpressure) || interpolating) {
    const int32_t timeout_ms =
        interpolating ? 20 : REXCVAR_GET(presenter_strict_guest_output_backpressure_timeout_ms);
    std::unique_lock<std::mutex> producer_wait_lock(
        guest_output_mailbox_producer_wait_mutex_);
    auto ready_consumed = [&]() {
      uint32_t acquired_and_ready =
          guest_output_mailbox_acquired_and_ready_.load(std::memory_order_acquire);
      return (acquired_and_ready & 3) == ((acquired_and_ready >> 2) & 3);
    };
    if (!ready_consumed()) {
      if (timeout_ms <= 0) {
        guest_output_mailbox_producer_wait_condition_.wait(producer_wait_lock, ready_consumed);
      } else {
        guest_output_mailbox_producer_wait_condition_.wait_for(
            producer_wait_lock, std::chrono::milliseconds(timeout_ms), ready_consumed);
      }
    }
  }

  // A deferred output (frame interpolation's exact frame) must not be taken for painting before
  // its time. Stored before the image is published, so no consumer can see the new ready image
  // without the hold (a value of 0 means no hold for the image being published).
  int64_t hold_until_ns = 0;
  if (is_active && present_not_before.time_since_epoch().count()) {
    const int64_t present_not_before_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(present_not_before.time_since_epoch())
            .count();
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    if (present_not_before_ns > now_ns) {
      hold_until_ns = present_not_before_ns;
    }
  }
  guest_output_hold_until_ns_.store(hold_until_ns, std::memory_order_release);

  // Make the new image the next to present on the host (the "ready" one),
  // replacing the one already specified as the next (dropping it instead of
  // enqueueing the new image after it) to achieve the lowest latency (also,
  // after switching from UI thread painting to doing it in the guest output
  // thread, will immediately recover to having the latest frame always sent to
  // the host present call on the CPU and all frames reaching a present call).
  uint32_t last_acquired_and_ready =
      guest_output_mailbox_acquired_and_ready_.load(std::memory_order_relaxed);
  // Desired acquired = current acquired (changed only by the consumers).
  // Desired ready = current writable.
  // memory_order_acq_rel to acquire the new writable image and to release the
  // current one (to let the consumers take it, from ready to acquired).
  while (!guest_output_mailbox_acquired_and_ready_.compare_exchange_weak(
      last_acquired_and_ready,
      (last_acquired_and_ready & 3) | (guest_output_mailbox_writable_ << 2),
      std::memory_order_acq_rel, std::memory_order_relaxed)) {}
  // Now, it's known that `ready == writable` on the host presentation side.
  // Take the next `writable` with this assumption about its current value in
  // mind.
  uint32_t last_acquired = last_acquired_and_ready & 3;
  if (last_acquired == guest_output_mailbox_writable_) {
    // The new image has already been acquired by the time the compare-exchange
    // loop has finished (acquired == ready == currently writable).
    // It's a valid situation from the ownership perspective, and the semantics
    // of the weak compare-exchange explicitly permit spurious `false` results.
    // (3 - a - b) % 3 cannot be used here, as (3 - a - a) % 3 results in `a` -
    // the same index.
    // Take any free image. Preferably using + 1, not ^ 1, so if the guest needs
    // to await any GPU work referencing the image, it will wait for the frame 3
    // frames ago, not 2, if this happens repeatedly.
    guest_output_mailbox_writable_ = (guest_output_mailbox_writable_ + 1) % 3;
  } else {
    // Take the image other than the last acquired one and the new one,
    // currently not accessible to the host presentation.
    guest_output_mailbox_writable_ = (3 - last_acquired - guest_output_mailbox_writable_) % 3;
  }

  // Trigger the presentation on the host.
  PaintResult paint_result = PaintResult::kNotPresented;
  {
    std::lock_guard<std::mutex> paint_mode_mutex_lock(paint_mode_mutex_);
    if (hold_until_ns && paint_mode_ != PaintMode::kNone) {
      // Hand the presentation to PresentDelayThread, which paints it (or asks the UI thread to)
      // when it is due: the refreshing thread, the GPU command processor, does not wait for the
      // exact frame's present and can go on with the guest's next frame.
      {
        std::lock_guard<std::mutex> delay_lock(present_delay_mutex_);
        present_delay_pending_ = true;
        present_delay_due_ = present_not_before;
      }
      present_delay_condition_.notify_one();
    } else {
      switch (paint_mode_) {
        case PaintMode::kNone:
          // Neither painting nor window paint requesting is accessible.
          break;
        case PaintMode::kUIThreadOnRequest:
          // Only window paint requesting is accessible.
          RequestPaintOrConnectionRecoveryViaWindow(true);
          break;
        case PaintMode::kGuestOutputThreadImmediately:
          // Both painting and window paint requesting are accessible.
          if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable) {
            paint_result = PaintAndPresent(false);
            if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedOutdated) {
              RequestPaintOrConnectionRecoveryViaWindow(true);
            }
          }
          break;
      }
    }
  }
  // Handle GPU loss when not in the middle of the function anymore, and
  // lifecycle management from the GPU loss callback is fine on the UI thread.
  if (host_gpu_loss_callback_) {
    if (paint_result == PaintResult::kGpuLostResponsible) {
      host_gpu_loss_callback_(true, false);
    } else if (paint_result == PaintResult::kGpuLostExternally) {
      host_gpu_loss_callback_(false, false);
    }
  }

  return is_active;
}

void Presenter::PresentDelayThread() {
  std::unique_lock<std::mutex> delay_lock(present_delay_mutex_);
  for (;;) {
    present_delay_condition_.wait(
        delay_lock, [this] { return present_delay_shutdown_ || present_delay_pending_; });
    if (present_delay_shutdown_) {
      break;
    }
    const auto due = present_delay_due_;
    const bool held = present_delay_held_;
    delay_lock.unlock();
    const auto now = std::chrono::steady_clock::now();
    if (due > now) {
      // Sleep most of the way, then spin the last stretch: the present is due within a fraction of
      // a millisecond so the two presents of a guest frame stay evenly spaced.
      if (due - now > std::chrono::microseconds(1200)) {
        std::this_thread::sleep_until(due - std::chrono::microseconds(1200));
      }
      while (std::chrono::steady_clock::now() < due) {
        std::this_thread::yield();
      }
    }
    delay_lock.lock();
    present_delay_pending_ = false;
    present_delay_held_ = false;
    delay_lock.unlock();
    // Serialized with the UI thread and the guest output thread exactly as a paint from the guest
    // output thread is (paint_mode_mutex_ held while painting).
    {
      std::lock_guard<std::mutex> paint_mode_mutex_lock(paint_mode_mutex_);
      if (held) {
        if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable) {
          if (paint_mode_ == PaintMode::kGuestOutputThreadImmediately) {
            guest_output_held_paint_.store(true, std::memory_order_release);
            PaintAndPresent(false);
            guest_output_held_paint_.store(false, std::memory_order_release);
            if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedOutdated) {
              RequestPaintOrConnectionRecoveryViaWindow(true);
            }
          } else if (paint_mode_ == PaintMode::kUIThreadOnRequest) {
            // The UI thread paints it (a paint already pending for the in-between frame paints
            // that one first, see ConsumeGuestOutput).
            guest_output_held_paint_.store(true, std::memory_order_release);
            RequestPaintOrConnectionRecoveryViaWindow(true);
          }
        } else {
          // Cannot paint the held output anymore (connection lost): drop it, and request a
          // repaint of the latest mailbox output if anything is still paintable.
          guest_output_held_paint_.store(false, std::memory_order_release);
          {
            std::lock_guard<std::mutex> held_lock(present_delay_mutex_);
            guest_output_held_valid_ = false;
          }
          guest_output_held_condition_.notify_all();
          if (paint_mode_ != PaintMode::kNone) {
            RequestPaintOrConnectionRecoveryViaWindow(true);
          }
        }
      } else if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable) {
        if (paint_mode_ == PaintMode::kGuestOutputThreadImmediately) {
          PaintAndPresent(false);
          if (surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedOutdated) {
            RequestPaintOrConnectionRecoveryViaWindow(true);
          }
        } else if (paint_mode_ == PaintMode::kUIThreadOnRequest) {
          RequestPaintOrConnectionRecoveryViaWindow(true);
        }
      } else if (paint_mode_ != PaintMode::kNone) {
        RequestPaintOrConnectionRecoveryViaWindow(true);
      }
    }
    delay_lock.lock();
  }
  guest_output_held_valid_ = false;
  guest_output_held_condition_.notify_all();
}

bool Presenter::CanHoldGuestOutput() const {
  if (!SupportsHeldGuestOutput()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(paint_mode_mutex_);
  return (paint_mode_ == PaintMode::kGuestOutputThreadImmediately ||
          paint_mode_ == PaintMode::kUIThreadOnRequest) &&
         surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable;
}

void Presenter::ScheduleHeldGuestOutput(std::chrono::steady_clock::time_point due) {
  bool wake = false;
  {
    std::lock_guard<std::mutex> delay_lock(present_delay_mutex_);
    if (!present_delay_shutdown_ && guest_output_held_valid_ && !guest_output_held_due_set_) {
      guest_output_held_due_set_ = true;
      present_delay_held_ = true;
      present_delay_due_ = due;
      present_delay_pending_ = true;
      wake = true;
    }
  }
  if (wake) {
    present_delay_condition_.notify_one();
  }
}

void Presenter::StopPresentDelayThread() {
  if (!present_delay_thread_.joinable()) {
    return;
  }
  {
    std::lock_guard<std::mutex> delay_lock(present_delay_mutex_);
    present_delay_shutdown_ = true;
  }
  present_delay_condition_.notify_all();
  present_delay_thread_.join();
}

void Presenter::RecordGuestFrameLocked() {
  guest_frame_timestamps_[guest_frame_timestamp_next_] = std::chrono::steady_clock::now();
  guest_frame_timestamp_next_ = (guest_frame_timestamp_next_ + 1) % kGuestFrameTimestampCount;
  guest_frame_timestamp_count_ = std::min(guest_frame_timestamp_count_ + 1, kGuestFrameTimestampCount);
  ++guest_frame_total_count_;
}

void Presenter::SetGuestFrameStatsEnabled(bool enabled) {
  const bool was_enabled = GuestFrameStatsEnabled();
  if (enabled == was_enabled) {
    return;
  }
  if (!enabled) {
    guest_frame_stats_enabled_.store(false, std::memory_order_relaxed);
    return;
  }

  std::lock_guard<std::mutex> stats_lock(guest_frame_stats_mutex_);
  guest_frame_timestamps_ = {};
  guest_frame_timestamp_next_ = 0;
  guest_frame_timestamp_count_ = 0;
  guest_frame_total_count_ = 0;
  guest_frame_last_wait_us_ = 0;
  guest_frame_wait_accumulator_us_.store(0, std::memory_order_relaxed);
  guest_frame_gpu_span_us_.store(0, std::memory_order_relaxed);
  guest_frame_gpu_draw_us_.store(0, std::memory_order_relaxed);
  guest_frame_gpu_resolve_us_.store(0, std::memory_order_relaxed);
  guest_frame_gpu_dump_us_.store(0, std::memory_order_relaxed);
  guest_frame_stats_enabled_.store(true, std::memory_order_relaxed);
}

Presenter::GuestFrameStats Presenter::GetGuestFrameStats() const {
  if (!GuestFrameStatsEnabled()) {
    return {};
  }

  // Average over up to the last second of frames. Measuring the window from
  // the oldest in-window frame to the present time (rather than to the newest
  // frame) makes the reported FPS decay naturally when the guest stops
  // producing frames instead of freezing at the last value.
  constexpr std::chrono::steady_clock::duration kWindow = std::chrono::seconds(1);
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
  const std::chrono::steady_clock::time_point window_start = now - kWindow;

  GuestFrameStats stats;
  std::lock_guard<std::mutex> stats_lock(guest_frame_stats_mutex_);
  stats.frame_count = guest_frame_total_count_;
  stats.wait_ms = double(guest_frame_last_wait_us_) / 1000.0;
  stats.gpu_ms = double(guest_frame_gpu_span_us_.load(std::memory_order_relaxed)) / 1000.0;
  stats.gpu_draw_ms = double(guest_frame_gpu_draw_us_.load(std::memory_order_relaxed)) / 1000.0;
  stats.gpu_resolve_ms =
      double(guest_frame_gpu_resolve_us_.load(std::memory_order_relaxed)) / 1000.0;
  stats.gpu_dump_ms = double(guest_frame_gpu_dump_us_.load(std::memory_order_relaxed)) / 1000.0;
  size_t frames_in_window = 0;
  // The newest frame before the window, if there is one (none: the history doesn't reach it).
  std::chrono::steady_clock::time_point before_window{};
  std::chrono::steady_clock::time_point oldest_in_window;
  std::chrono::steady_clock::time_point newest_in_window;
  for (size_t i = 0; i < guest_frame_timestamp_count_; ++i) {
    // Walk from the newest sample backwards.
    size_t index =
        (guest_frame_timestamp_next_ + kGuestFrameTimestampCount - 1 - i) %
        kGuestFrameTimestampCount;
    const std::chrono::steady_clock::time_point timestamp = guest_frame_timestamps_[index];
    if (timestamp < window_start) {
      before_window = timestamp;
      break;
    }
    if (!frames_in_window) {
      newest_in_window = timestamp;
    }
    oldest_in_window = timestamp;
    ++frames_in_window;
  }
  if (!frames_in_window) {
    return stats;
  }
  const double span_to_now_seconds =
      std::chrono::duration_cast<std::chrono::duration<double>>(now - oldest_in_window).count();
  double span_between_frames_seconds = 0.0;
  if (frames_in_window >= 2) {
    span_between_frames_seconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(newest_in_window -
                                                                  oldest_in_window)
            .count();
  }
  if (span_between_frames_seconds > 0.0 && span_to_now_seconds > 0.0) {
    const double mean_interval_seconds =
        span_between_frames_seconds / double(frames_in_window - 1);
    stats.frame_time_ms = mean_interval_seconds * 1000.0;
    // Rate = frame intervals per second, not frames per second: N frames span
    // only N - 1 intervals, so dividing the frame count by the span reads up
    // to one FPS high (oscillating with sampling phase, e.g. 140-141 at a
    // steady 140). The partial interval elapsed since the newest frame is
    // included so a steady source reads exactly its rate regardless of
    // phase, but clamped to one interval so the estimate still decays toward
    // zero when the guest stops producing frames.
    const double partial_interval = std::min(
        (span_to_now_seconds - span_between_frames_seconds) / mean_interval_seconds, 1.0);
    stats.fps = (double(frames_in_window - 1) + partial_interval) / span_to_now_seconds;
  } else if (span_to_now_seconds > 0.0) {
    // A single frame in the window (or coincident timestamps): no interval to
    // measure, keep the frame-count estimate.
    stats.fps = double(frames_in_window) / span_to_now_seconds;
    stats.frame_time_ms = 1000.0 / stats.fps;
  }
  // After a stall (a pipeline build, a blocked GPU thread), the frames queued behind it come out
  // a few ms apart: their intervals say thousands of frames per second. No more frames can have
  // come than the window's frames over the real time it covers: the whole window when an older
  // frame exists (no rate from a burst after a gap), else from its oldest frame (at the start of
  // the history, as before). That bounds the rate; the frame time follows.
  if (stats.fps > 0.0 && REXCVAR_GET(guest_frame_rate_bounded)) {
    const std::chrono::steady_clock::time_point covered_from =
        before_window.time_since_epoch().count() != 0 ? window_start : oldest_in_window;
    const double covered_seconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(now - covered_from).count();
    if (covered_seconds > 0.0) {
      const double bound = double(frames_in_window) / covered_seconds;
      if (stats.fps > bound) {
        stats.fps = bound;
        stats.frame_time_ms = std::max(stats.frame_time_ms, 1000.0 / bound);
      }
    }
  }
  return stats;
}

void Presenter::ReloadGuestOutputPaintConfigFromCvars() {
  SetGuestOutputPaintConfigFromUIThread(BuildGuestOutputPaintConfigFromCVar());
}

void Presenter::SetGuestOutputPaintConfigFromUIThread(const GuestOutputPaintConfig& new_config) {
  // For simplicity, this may be called externally repeatedly.
  // Lock the mutex only when something has been modified, and also don't
  // request UI thread guest output redraws when not needed.
  bool modified = false;
  bool request_repaint = false;
  if (guest_output_paint_config_.GetEffect() != new_config.GetEffect()) {
    modified = true;
    request_repaint = true;
  }
#if defined(REX_HAS_FIDELITYFX_SDK)
  if (guest_output_paint_config_.GetFsrSharpnessReduction() !=
      new_config.GetFsrSharpnessReduction()) {
    modified = true;
    if (new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr2 ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr3) {
      request_repaint = true;
    }
  }
  if (guest_output_paint_config_.GetCasAdditionalSharpness() !=
      new_config.GetCasAdditionalSharpness()) {
    modified = true;
    if (new_config.GetEffect() == GuestOutputPaintConfig::Effect::kCas ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr2 ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr3) {
      request_repaint = true;
    }
  }
#endif
  if (guest_output_paint_config_.GetDither() != new_config.GetDither()) {
    modified = true;
    request_repaint = true;
  }
#if defined(REX_HAS_FIDELITYFX_SDK)
  if (guest_output_paint_config_.GetFsrQualityMode() != new_config.GetFsrQualityMode()) {
    modified = true;
    if (new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr2 ||
        new_config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr3) {
      request_repaint = true;
    }
  }
#endif
  if (modified) {
    {
      std::unique_lock<std::mutex> config_lock(guest_output_paint_config_mutex_);
      guest_output_paint_config_ = new_config;
    }
    // Coarsely check the availability of painting and of the window (for
    // calling RequestPaint) via paint_mode_ because the actual painting
    // connection state may currently be owned not by the UI thread.
    if (request_repaint && paint_mode_ != PaintMode::kNone) {
      if (is_in_ui_thread_paint_) {
        // Defer until the end of the current paint if called from, for
        // instance, a UI drawer.
        request_guest_output_paint_after_current_ui_thread_paint_ = true;
      } else {
        RequestPaintOrConnectionRecoveryViaWindow(true);
      }
    }
  }
}

void Presenter::AddUIDrawerFromUIThread(UIDrawer* drawer, size_t z_order) {
  assert_not_null(drawer);
  // Obtain whether the iterator list was empty before erasing in case of
  // replacing with a new entry with a different Z order happens.
  bool drawers_were_empty = ui_drawers_.empty();
  uint64_t drawer_last_draw = UINT64_MAX;
  // Check if already added.
  for (auto it_existing = ui_drawers_.begin(); it_existing != ui_drawers_.end(); ++it_existing) {
    if (it_existing->second.drawer != drawer) {
      continue;
    }
    if (it_existing->first == z_order) {
      return;
    }
    // Keep the same last draw index to prevent the drawer from being executed
    // twice if increasing its Z order during the drawer loop.
    drawer_last_draw = it_existing->second.last_draw;
    // If removing the drawer that is the next in the current drawer loop, skip
    // it (in a multimap, only one element iterator is invalidated).
    if (is_executing_ui_drawers_ && ui_draw_next_iterator_ == it_existing) {
      ++ui_draw_next_iterator_;
    }
    ui_drawers_.erase(it_existing);
    break;
  }
  auto it_new = ui_drawers_.emplace(z_order, UIDrawerReference(drawer, drawer_last_draw));
  // If adding to the Z layer currently being processed (for drawing, from the
  // lowest to the highest), or to layers in between the current and the
  // previously next, make sure the new drawer is executed too.
  if (is_executing_ui_drawers_ && z_order >= ui_draw_current_z_order_ &&
      (ui_draw_next_iterator_ == ui_drawers_.end() || z_order < ui_draw_next_iterator_->first)) {
    ui_draw_next_iterator_ = it_new;
  }
  HandleUIDrawersChangeFromUIThread(drawers_were_empty);
}

void Presenter::RemoveUIDrawerFromUIThread(UIDrawer* drawer) {
  assert_not_null(drawer);
  for (auto it_existing = ui_drawers_.begin(); it_existing != ui_drawers_.end(); ++it_existing) {
    if (it_existing->second.drawer != drawer) {
      continue;
    }
    // If removing the drawer that is the next in the current drawer loop, skip
    // it (in a multimap, only one element iterator is invalidated).
    if (is_executing_ui_drawers_ && ui_draw_next_iterator_ == it_existing) {
      ++ui_draw_next_iterator_;
    }
    ui_drawers_.erase(it_existing);
    HandleUIDrawersChangeFromUIThread(false);
    return;
  }
}

bool Presenter::GuestFramesDrivePaint() const {
  if (!REXCVAR_GET(present_variable_refresh)) {
    return false;
  }
  // While the game draws; in the launcher or a loading screen that draws nothing, the UI repaints
  // itself as usual.
  const int64_t last = last_guest_refresh_ns_.load(std::memory_order_relaxed);
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  return last && now - last < 100'000'000;
}

void Presenter::RequestUIPaintFromUIThread() {
  if (is_in_ui_thread_paint_) {
    // The paint request will be done once in the end of PaintFromUIThread
    // according to the actual state at the moment that happens. It's common for
    // drawers to call this (even every frame), and no need to do too many OS
    // paint request calls.
    request_ui_paint_after_current_ui_thread_paint_ = true;
    return;
  }
  // The connection state may be owned by the guest output thread now rather
  // than the UI thread, check whether it's not pointless to make the request
  // coarsely via paint_mode_.
  if (!ui_drawers_.empty() && paint_mode_ != PaintMode::kNone) {
    // The window must be present, otherwise the conditions wouldn't have been
    // met.
    window_->RequestPaint();
  }
}

bool Presenter::InitializeCommonSurfaceIndependent() {
  {
    std::lock_guard<std::mutex> config_lock(guest_output_paint_config_mutex_);
    guest_output_paint_config_ = BuildGuestOutputPaintConfigFromCVar();
  }

  // Initialize UI frame rate limiting.
#if REX_PLATFORM_WIN32
  dxgi_ui_tick_thread_ = std::thread(&Presenter::DXGIUITickThread, this);
#endif  // XE_PLATFORM

  // Deferred guest output presentation (frame interpolation's exact frame).
  if (!present_delay_thread_.joinable()) {
    present_delay_thread_ = std::thread(&Presenter::PresentDelayThread, this);
  }

  return true;
}

std::unique_lock<std::mutex> Presenter::ConsumeGuestOutput(
    uint32_t& mailbox_index_or_max_if_inactive_out, GuestOutputProperties* properties_out,
    GuestOutputPaintConfig* paint_config_out) {
  if (paint_config_out) {
    // Get the up-to-date guest output paint configuration settings set by the
    // UI thread.
    std::unique_lock<std::mutex> config_lock(guest_output_paint_config_mutex_);
    *paint_config_out = guest_output_paint_config_;
  }

  // Lock the mutex to make sure the image that will be acquired now is owned
  // exclusively by the calling thread for the time while this mutex is still
  // locked (it needs to be held by the consumer while working with anything
  // that depends on the image now being acquired or its index in the mailbox).
  std::unique_lock<std::mutex> consumer_lock(guest_output_mailbox_consumer_mutex_);
  if (guest_output_held_paint_.load(std::memory_order_acquire)) {
    // The held output (frame interpolation's exact frame) is due. If a newer output in the mailbox
    // has not been painted yet (the in-between frame, when painting from the UI thread), paint
    // that one first, keeping the held request for the next paint.
    bool taken = false;
    {
      std::lock_guard<std::mutex> delay_lock(present_delay_mutex_);
      const uint32_t acquired_and_ready =
          guest_output_mailbox_acquired_and_ready_.load(std::memory_order_acquire);
      const bool newer_ready = (acquired_and_ready & 3) != ((acquired_and_ready >> 2) & 3);
      if (guest_output_held_valid_ && !newer_ready) {
        guest_output_held_valid_ = false;
        taken = true;
      }
    }
    if (taken) {
      guest_output_held_paint_.store(false, std::memory_order_release);
      const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      if (GuestFrameStatsEnabled() && REXCVAR_GET(guest_frame_stats_presented)) {
        std::lock_guard<std::mutex> stats_lock(guest_frame_stats_mutex_);
        RecordGuestFrameLocked();
      }
      g_shown_frame_since_ns.store(now_ns, std::memory_order_relaxed);
      g_cadence_new_guest_frame.store(true, std::memory_order_relaxed);
      g_paint_acquired_new_output.store(true, std::memory_order_relaxed);
      const GuestOutputProperties& properties = guest_output_properties_[kGuestOutputHeldIndex];
      mailbox_index_or_max_if_inactive_out = properties.IsActive() ? kGuestOutputHeldIndex : UINT32_MAX;
      if (properties_out) {
        *properties_out = properties;
      }
      guest_output_held_condition_.notify_all();
      return std::move(consumer_lock);
    }
  }
  // Acquire the up-to-date ready guest image (may be new, in this case the last
  // acquired one will be released, or still the same or no refresh has happened
  // since the last consumption).
  // memory_order_relaxed here because the ready index from this load will be
  // used directly only if it's the same as during the last consumption - thus
  // the image has already been acquired previously, no need for
  // memory_order_acquire (if the image has been acquired by a different
  // consumer though, the consumer mutex performs memory access ordering).
  uint32_t old_acquired_and_ready =
      guest_output_mailbox_acquired_and_ready_.load(std::memory_order_relaxed);
  // Desired acquired = current ready.
  // Desired ready = current ready (changed only by the producer).
  uint32_t desired_acquired_and_ready =
      (old_acquired_and_ready & ~uint32_t(3)) | (old_acquired_and_ready >> 2);
  // present_frame_pacing: keep the shown frame until it has been up for its share of refreshes.
  const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
  if (desired_acquired_and_ready != old_acquired_and_ready) {
    // A deferred guest output (frame interpolation's exact frame) is held until its time, so a
    // paint triggered by something else (a UI tick with the overlay on) cannot show it early.
    const int64_t held_until = guest_output_hold_until_ns_.load(std::memory_order_acquire);
    if (held_until && now_ns < held_until) {
      desired_acquired_and_ready = old_acquired_and_ready;
    }
  }
  if (desired_acquired_and_ready != old_acquired_and_ready) {
    const int64_t hold_ns = PacingHoldNs();
    const int64_t since = g_shown_frame_since_ns.load(std::memory_order_relaxed);
    if (hold_ns && since && now_ns - since < hold_ns && now_ns - since >= 0) {
      desired_acquired_and_ready = old_acquired_and_ready;
    }
  }
  // Either the same image as during the last consumption, or a new one, is
  // satisfying. However, if it's new, using memory_order_acq_rel to acquire the
  // new ready image (to make it acquired) and to release the old acquired image
  // (to let the producer take it as writable).
  while (old_acquired_and_ready != desired_acquired_and_ready &&
         !guest_output_mailbox_acquired_and_ready_.compare_exchange_weak(
             old_acquired_and_ready, desired_acquired_and_ready, std::memory_order_acq_rel,
             std::memory_order_relaxed)) {
    desired_acquired_and_ready =
        (old_acquired_and_ready & ~uint32_t(3)) | (old_acquired_and_ready >> 2);
  }
  if (old_acquired_and_ready != desired_acquired_and_ready) {
    // guest_frame_stats_presented: a new guest frame taken for painting.
    if (GuestFrameStatsEnabled() && REXCVAR_GET(guest_frame_stats_presented)) {
      std::lock_guard<std::mutex> stats_lock(guest_frame_stats_mutex_);
      RecordGuestFrameLocked();
    }
    g_shown_frame_since_ns.store(now_ns, std::memory_order_relaxed);
    guest_output_mailbox_producer_wait_condition_.notify_all();
    g_cadence_new_guest_frame.store(true, std::memory_order_relaxed);
    g_paint_acquired_new_output.store(true, std::memory_order_relaxed);
  }
  uint32_t mailbox_index = desired_acquired_and_ready & 3;
  // Give the current acquired image to the caller, or UINT32_MAX if it's
  // inactive.
  const GuestOutputProperties& properties = guest_output_properties_[mailbox_index];
  mailbox_index_or_max_if_inactive_out = properties.IsActive() ? mailbox_index : UINT32_MAX;
  if (properties_out) {
    *properties_out = properties;
  }
  return std::move(consumer_lock);
}

Presenter::GuestOutputPaintFlow Presenter::GetGuestOutputPaintFlow(
    const GuestOutputProperties& properties, uint32_t host_rt_width, uint32_t host_rt_height,
    uint32_t max_rt_width, uint32_t max_rt_height, const GuestOutputPaintConfig& config) const {
  GuestOutputPaintFlow flow = {};

  // FIXME(Triang3l): Configuration variables racing with per-game config
  // loading.

  assert_not_zero(max_rt_width);
  assert_not_zero(max_rt_height);

  // Initialize one clear rectangle for the case of drawing no guest output, for
  // consistency with fewer state dependencies.
  flow.letterbox_clear_rectangle_count = 1;
  flow.letterbox_clear_rectangles[0].width = host_rt_width;
  flow.letterbox_clear_rectangles[0].height = host_rt_height;

  // For safety such as division by zero prevention.
  if (!properties.IsActive() || !host_rt_width || !host_rt_height ||
      !surface_width_in_paint_connection_ || !surface_height_in_paint_connection_) {
    return flow;
  }

  flow.properties = properties;

  // Multiplication-division rounding to the nearest.
  auto rescale_unsigned = [](uint32_t value, uint32_t new_scale, uint32_t old_scale) -> uint32_t {
    return uint32_t((uint64_t(value) * new_scale + (old_scale >> 1)) / old_scale);
  };
  auto rescale_signed = [](int32_t value, uint32_t new_scale, uint32_t old_scale) -> int32_t {
    // Plus old_scale / 2 for positive values, minus old_scale / 2 for
    // negative values for consistent rounding for both positive and
    // negative values (as the `/` operator rounds towards zero).
    // Example:
    // (-3 - 1) / 3 == -1
    // (-2 - 1) / 3 == -1
    // (-1 - 1) / 3 == 0
    // ---
    // (0 + 1) / 3 == 0
    // (1 + 1) / 3 == 0
    // (2 + 1) / 3 == 1
    return int32_t((int64_t(value) * new_scale + int32_t(old_scale >> 1) * (value < 0 ? -1 : 1)) /
                   old_scale);
  };

  // Final output location and dimensions.
  // All host location calculations are DPI-independent, conceptually depending
  // only on the aspect ratios, not the absolute values.
  uint32_t output_width, output_height;
  if (uint64_t(surface_width_in_paint_connection_) * properties.display_aspect_ratio_y >
      uint64_t(surface_height_in_paint_connection_) * properties.display_aspect_ratio_x) {
    // The window is wider that the source - crop along Y to preserve the aspect
    // ratio while stretching throughout the entire surface's width, then limit
    // the Y cropping via letterboxing or stretching along X.
    uint32_t present_safe_area;
    if (config.GetAllowOverscanCutoff() && REXCVAR_GET(present_safe_area_y) > 0 &&
        REXCVAR_GET(present_safe_area_y) < 100) {
      present_safe_area = uint32_t(REXCVAR_GET(present_safe_area_y));
    } else {
      present_safe_area = 100;
    }
    // Scale the desired width by the H:W aspect ratio (inverse of W:H) to get
    // the height.
    output_height =
        rescale_unsigned(surface_width_in_paint_connection_, properties.display_aspect_ratio_y,
                         properties.display_aspect_ratio_x);
    bool letterbox = false;
    if (output_height * present_safe_area > surface_height_in_paint_connection_ * 100) {
      // Don't crop out more than the safe area margin - letterbox or stretch.
      output_height = rescale_unsigned(surface_height_in_paint_connection_, 100, present_safe_area);
      letterbox = true;
    }
    if (letterbox && REXCVAR_GET(present_letterbox)) {
      output_width = rescale_unsigned(surface_height_in_paint_connection_ * 100,
                                      properties.display_aspect_ratio_x,
                                      properties.display_aspect_ratio_y * present_safe_area);
      // output_width might have been rounded up already by rescale_unsigned, so
      // rounding down in this division.
      flow.output_x = (int32_t(surface_width_in_paint_connection_) - int32_t(output_width)) / 2;
    } else {
      output_width = surface_width_in_paint_connection_;
      flow.output_x = 0;
    }
    // output_height might have been rounded up already by rescale_unsigned, so
    // rounding down in this division.
    flow.output_y = (int32_t(surface_height_in_paint_connection_) - int32_t(output_height)) / 2;
  } else {
    // The window is taller that the source - crop along X to preserve the
    // aspect ratio while stretching throughout the entire surface's height,
    // then limit the X cropping via letterboxing or stretching along Y.
    uint32_t present_safe_area;
    if (config.GetAllowOverscanCutoff() && REXCVAR_GET(present_safe_area_x) > 0 &&
        REXCVAR_GET(present_safe_area_x) < 100) {
      present_safe_area = uint32_t(REXCVAR_GET(present_safe_area_x));
    } else {
      present_safe_area = 100;
    }
    // Scale the desired height by the W:H aspect ratio to get the width.
    output_width =
        rescale_unsigned(surface_height_in_paint_connection_, properties.display_aspect_ratio_x,
                         properties.display_aspect_ratio_y);
    bool letterbox = false;
    if (output_width * present_safe_area > surface_width_in_paint_connection_ * 100) {
      // Don't crop out more than the safe area margin - letterbox or stretch.
      output_width = rescale_unsigned(surface_width_in_paint_connection_, 100, present_safe_area);
      letterbox = true;
    }
    if (letterbox && REXCVAR_GET(present_letterbox)) {
      output_height = rescale_unsigned(surface_width_in_paint_connection_ * 100,
                                       properties.display_aspect_ratio_y,
                                       properties.display_aspect_ratio_x * present_safe_area);
      // output_height might have been rounded up already by rescale_unsigned,
      // so rounding down in this division.
      flow.output_y = (int32_t(surface_height_in_paint_connection_) - int32_t(output_height)) / 2;
    } else {
      output_height = surface_height_in_paint_connection_;
      flow.output_y = 0;
    }
    // output_width might have been rounded up already by rescale_unsigned, so
    // rounding down in this division.
    flow.output_x = (int32_t(surface_width_in_paint_connection_) - int32_t(output_width)) / 2;
  }

  // Convert the location from surface pixels (which have 1:1 aspect ratio
  // relatively to the physical display) to render target pixels (the render
  // target size may be arbitrary with any aspect ratio, but if it's different
  // than the surface size, the OS is expected to stretch it to the surface
  // boundaries), preserving the aspect ratio.
  if (host_rt_width != surface_width_in_paint_connection_) {
    flow.output_x =
        rescale_signed(flow.output_x, host_rt_width, surface_width_in_paint_connection_);
    output_width =
        rescale_unsigned(output_width, host_rt_width, surface_width_in_paint_connection_);
  }
  if (host_rt_height != surface_height_in_paint_connection_) {
    flow.output_y =
        rescale_signed(flow.output_y, host_rt_height, surface_height_in_paint_connection_);
    output_height =
        rescale_unsigned(output_height, host_rt_height, surface_height_in_paint_connection_);
  }

  // The out-of-bounds checks are needed for correct letterbox calculations.
  // Though this normally shouldn't happen, but in case of rounding issues with
  // extreme values.
  int32_t output_right = flow.output_x + int32_t(output_width);
  int32_t output_bottom = flow.output_y + int32_t(output_height);
  // In rare cases (for example, when surface and render-target coordinate
  // spaces diverge unexpectedly), the computed output may become anchored at
  // the top-left and smaller than the host render target. This results in only
  // a top-left region being presented with black right/bottom areas.
  if (flow.output_x >= 0 && flow.output_y >= 0 && flow.output_x <= 1 && flow.output_y <= 1 &&
      output_width < host_rt_width && output_height < host_rt_height) {
    static std::atomic<bool> logged_top_left_expand = false;
    if (!logged_top_left_expand.exchange(true)) {
      REXLOG_WARN(
          "Presenter: expanding guest output from {}x{} to host render target "
          "{}x{} to avoid top-left-only presentation",
          output_width, output_height, host_rt_width, host_rt_height);
    }
    output_width = host_rt_width;
    output_height = host_rt_height;
    output_right = int32_t(output_width);
    output_bottom = int32_t(output_height);
  }
  if (!output_width || !output_height || output_right <= 0 || output_bottom <= 0 ||
      flow.output_x >= int32_t(host_rt_width) || flow.output_y >= int32_t(host_rt_height)) {
    return flow;
  }

  // The output image may have a part of it outside the final render target (if
  // using the overscan area to stretch the image to the entire surface while
  // preserving the guest aspect ratio if it differs from the host one, for
  // instance). While the final render target size is known to be within the
  // host render target / image size limit, the intermediate images may be
  // larger than that as they include the overscan area that will be outside the
  // screen. Make sure the intermediate images can't be larger than the maximum
  // render target size.
  uint32_t output_width_clamped = std::min(output_width, max_rt_width);
  uint32_t output_height_clamped = std::min(output_height, max_rt_height);

#if defined(REX_HAS_FIDELITYFX_SDK)
  if (config.GetEffect() == GuestOutputPaintConfig::Effect::kCas ||
      config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr ||
      config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr2 ||
      config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr3) {
    // FidelityFX Super Resolution and Contrast Adaptive Sharpening only work
    // good for up to 2x2 upscaling due to the way they fetch texels.
    // CAS is primarily a sharpening filter, not an upscaling one (its upscaling
    // eliminates reduces blurriness, but doesn't preserve the shapes of edges,
    // and executing it multiple times will only result in oversharpening. So,
    // using it for scales only of up to 2x2, then simply stretching with
    // bilinear filtering.
    // EASU of FSR, however, preserves edges, it's not supposed to blur them or
    // to make them jagged, so it can be executed multiple times - running
    // multiple EASU passes for scale factors of over 2x2.
    // Just one EASU pass rather than multiple for scaling to factors bigger
    // than 2x2 (especially significantly bigger, such as 1152x640 to 3840x2160,
    // or 3.333x3.375) results in blurry edges and an overall noisy look,
    // multiple passes improve visual stability.
    std::pair<uint32_t, uint32_t> ffx_last_size;
    if (flow.effect_count) {
      ffx_last_size = flow.effect_output_sizes[flow.effect_count - 1];
    } else {
      ffx_last_size.first = properties.frontbuffer_width;
      ffx_last_size.second = properties.frontbuffer_height;
    }
    bool is_temporal_effect = config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr2 ||
                              config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr3;
    bool temporal_quality_mode_forced =
        is_temporal_effect &&
        config.GetFsrQualityMode() != GuestOutputPaintConfig::FsrQualityMode::kAuto;
    if ((config.GetEffect() == GuestOutputPaintConfig::Effect::kFsr || is_temporal_effect) &&
        ((ffx_last_size.first < output_width_clamped ||
          ffx_last_size.second < output_height_clamped) ||
         temporal_quality_mode_forced)) {
      // AMD FidelityFX Super Resolution - upsample along at least one axis.
      // Using the output size clamped to the maximum render target size here as
      // EASU will always write to intermediate images, and RCAS supports only
      // 1:1.
      if (is_temporal_effect) {
        uint32_t temporal_input_width = ffx_last_size.first;
        uint32_t temporal_input_height = ffx_last_size.second;
        uint32_t quality_mode_render_width = 0;
        uint32_t quality_mode_render_height = 0;
        if (QueryTemporalFsrRenderResolutionFromQualityMode(
                output_width_clamped, output_height_clamped, config.GetFsrQualityMode(),
                quality_mode_render_width, quality_mode_render_height)) {
          quality_mode_render_width =
              std::max(uint32_t(1), std::min(quality_mode_render_width, output_width_clamped));
          quality_mode_render_height =
              std::max(uint32_t(1), std::min(quality_mode_render_height, output_height_clamped));
          if (quality_mode_render_width < temporal_input_width ||
              quality_mode_render_height < temporal_input_height) {
            temporal_input_width = quality_mode_render_width;
            temporal_input_height = quality_mode_render_height;
            if (temporal_input_width != ffx_last_size.first ||
                temporal_input_height != ffx_last_size.second) {
              assert_true(flow.effect_count < flow.effects.size());
              flow.effect_output_sizes[flow.effect_count] =
                  std::make_pair(temporal_input_width, temporal_input_height);
              // Pre-temporal quality mode may request a lower render
              // resolution. Use CAS resample since bilinear is not allowed in
              // intermediate passes.
              flow.effects[flow.effect_count++] = GuestOutputPaintEffect::kCasResample;
              ffx_last_size.first = temporal_input_width;
              ffx_last_size.second = temporal_input_height;
            }
          } else if (quality_mode_render_width > temporal_input_width ||
                     quality_mode_render_height > temporal_input_height) {
            LogTemporalFsrQualityModeInputLimitOnce();
          }
        }

        // A single temporal upscaler dispatch can target the final clamped
        // size directly, unlike the spatial multi-pass chain.
        ffx_last_size.first = output_width_clamped;
        ffx_last_size.second = output_height_clamped;
        assert_true(flow.effect_count < flow.effects.size());
        flow.effect_output_sizes[flow.effect_count] = ffx_last_size;
        flow.effects[flow.effect_count++] = GuestOutputPaintEffect::kFsrEasu;
      } else {
        uint32_t easu_max_passes = config.GetFsrMaxUpsamplingPasses();
        uint32_t easu_pass_count = 0;
        while (easu_pass_count < easu_max_passes &&
               (ffx_last_size.first < output_width_clamped ||
                ffx_last_size.second < output_height_clamped)) {
          ffx_last_size.first = std::min(ffx_last_size.first * uint32_t(2), output_width_clamped);
          ffx_last_size.second =
              std::min(ffx_last_size.second * uint32_t(2), output_height_clamped);
          assert_true(flow.effect_count < flow.effects.size());
          flow.effect_output_sizes[flow.effect_count] = ffx_last_size;
          flow.effects[flow.effect_count++] = GuestOutputPaintEffect::kFsrEasu;
          ++easu_pass_count;
        }
      }
      assert_true(flow.effect_count < flow.effects.size());
      flow.effect_output_sizes[flow.effect_count] = ffx_last_size;
      flow.effects[flow.effect_count++] = GuestOutputPaintEffect::kFsrRcas;
    } else {
      // AMD FidelityFX Contrast Adaptive Sharpening - sharpen or downsample, or
      // upsample up to 2x2 if CAS is specified to be used for upscaling too.
      // Using the unclamped output size as CAS may be the last pass - if a
      // bilinear pass is needed afterwards, and the CAS pass will be writing to
      // an intermediate image, the CAS pass output size will be clamped while
      // adding the bilinear stretch.
      std::pair<uint32_t, uint32_t> pre_cas_size = ffx_last_size;
      ffx_last_size.first = std::min(ffx_last_size.first * uint32_t(2), output_width);
      ffx_last_size.second = std::min(ffx_last_size.second * uint32_t(2), output_height);
      assert_true(flow.effect_count < flow.effects.size());
      flow.effect_output_sizes[flow.effect_count] = ffx_last_size;
      flow.effects[flow.effect_count++] = ffx_last_size == pre_cas_size
                                              ? GuestOutputPaintEffect::kCasSharpen
                                              : GuestOutputPaintEffect::kCasResample;
    }
  }
#endif  // defined(REX_HAS_FIDELITYFX_SDK)

  std::pair<uint32_t, uint32_t>* last_pre_bilinear_effect_size =
      flow.effect_count ? &flow.effect_output_sizes[flow.effect_count - 1] : nullptr;
  if (!last_pre_bilinear_effect_size || last_pre_bilinear_effect_size->first != output_width ||
      last_pre_bilinear_effect_size->second != output_height) {
    // If not using FidelityFX, or it has reached its upscaling capabilities,
    // but more is needed, stretch via bilinear filtering.
    // Clamp the output size of the last effect to the maximum render target
    // size because it will go to an intermediate image now.
    if (last_pre_bilinear_effect_size) {
#if defined(REX_HAS_FIDELITYFX_SDK)
      // RCAS only works for 1:1, clamping must be done explicitly for FSR.
      assert_false(flow.effects[flow.effect_count - 1] == GuestOutputPaintEffect::kFsrRcas &&
                   (last_pre_bilinear_effect_size->first > max_rt_width ||
                    last_pre_bilinear_effect_size->second > max_rt_height));
#endif
      last_pre_bilinear_effect_size->first =
          std::min(last_pre_bilinear_effect_size->first, max_rt_width);
      last_pre_bilinear_effect_size->second =
          std::min(last_pre_bilinear_effect_size->second, max_rt_height);
    }
    assert_true(flow.effect_count < flow.effects.size());
    flow.effect_output_sizes[flow.effect_count] = std::make_pair(output_width, output_height);
    flow.effects[flow.effect_count++] = GuestOutputPaintEffect::kBilinear;
  }

  assert_not_zero(flow.effect_count);

  if (config.GetDither()) {
    // Dithering must be applied only to the final effect since resampling and
    // sharpening filters may considering the dithering noise features and
    // amplify it.
    GuestOutputPaintEffect& last_effect = flow.effects[flow.effect_count - 1];
    switch (last_effect) {
      case GuestOutputPaintEffect::kBilinear:
        // Dithering has no effect for 1:1 copying of a 8bpc image.
        if (!properties.is_8bpc || flow.effect_count > 1 ||
            output_width != properties.frontbuffer_width ||
            output_height != properties.frontbuffer_height) {
          last_effect = GuestOutputPaintEffect::kBilinearDither;
        }
        break;
#if defined(REX_HAS_FIDELITYFX_SDK)
      case GuestOutputPaintEffect::kCasSharpen:
        last_effect = GuestOutputPaintEffect::kCasSharpenDither;
        break;
      case GuestOutputPaintEffect::kCasResample:
        last_effect = GuestOutputPaintEffect::kCasResampleDither;
        break;
      case GuestOutputPaintEffect::kFsrRcas:
        last_effect = GuestOutputPaintEffect::kFsrRcasDither;
        break;
#endif
      default:
        break;
    }
  }

#ifndef NDEBUG
  for (size_t i = 0; i + 1 < flow.effect_count; ++i) {
    assert_true(CanGuestOutputPaintEffectBeIntermediate(flow.effects[i]));
  }
  assert_true(CanGuestOutputPaintEffectBeFinal(flow.effects[flow.effect_count - 1]));
#endif

  // Calculate the letterbox geometry.
  if (flow.effect_count) {
    flow.letterbox_clear_rectangle_count = 0;
    uint32_t letterbox_mid_top = uint32_t(std::max(flow.output_y, int32_t(0)));
    // Top.
    if (letterbox_mid_top) {
      assert_true(flow.letterbox_clear_rectangle_count < flow.letterbox_clear_rectangles.size());
      GuestOutputPaintFlow::ClearRectangle& letterbox_clear_rectangle_top =
          flow.letterbox_clear_rectangles[flow.letterbox_clear_rectangle_count++];
      letterbox_clear_rectangle_top.x = 0;
      letterbox_clear_rectangle_top.y = 0;
      letterbox_clear_rectangle_top.width = host_rt_width;
      letterbox_clear_rectangle_top.height = letterbox_mid_top;
    }
    uint32_t letterbox_mid_bottom = std::min(uint32_t(output_bottom), host_rt_height);
    uint32_t letterbox_mid_height = letterbox_mid_bottom - letterbox_mid_top;
    // Middle-left.
    if (flow.output_x > 0) {
      assert_true(flow.letterbox_clear_rectangle_count < flow.letterbox_clear_rectangles.size());
      GuestOutputPaintFlow::ClearRectangle& letterbox_clear_rectangle_left =
          flow.letterbox_clear_rectangles[flow.letterbox_clear_rectangle_count++];
      letterbox_clear_rectangle_left.x = 0;
      letterbox_clear_rectangle_left.y = letterbox_mid_top;
      letterbox_clear_rectangle_left.width = uint32_t(flow.output_x);
      letterbox_clear_rectangle_left.height = letterbox_mid_height;
    }
    // Middle-right.
    if (uint32_t(output_right) < host_rt_width) {
      assert_true(flow.letterbox_clear_rectangle_count < flow.letterbox_clear_rectangles.size());
      GuestOutputPaintFlow::ClearRectangle& letterbox_clear_rectangle_right =
          flow.letterbox_clear_rectangles[flow.letterbox_clear_rectangle_count++];
      letterbox_clear_rectangle_right.x = uint32_t(output_right);
      letterbox_clear_rectangle_right.y = letterbox_mid_top;
      letterbox_clear_rectangle_right.width = host_rt_width - uint32_t(output_right);
      letterbox_clear_rectangle_right.height = letterbox_mid_height;
    }
    // Bottom.
    if (letterbox_mid_bottom < host_rt_height) {
      assert_true(flow.letterbox_clear_rectangle_count < flow.letterbox_clear_rectangles.size());
      GuestOutputPaintFlow::ClearRectangle& letterbox_clear_rectangle_top =
          flow.letterbox_clear_rectangles[flow.letterbox_clear_rectangle_count++];
      letterbox_clear_rectangle_top.x = 0;
      letterbox_clear_rectangle_top.y = letterbox_mid_bottom;
      letterbox_clear_rectangle_top.width = host_rt_width;
      letterbox_clear_rectangle_top.height = host_rt_height - letterbox_mid_bottom;
    }
  }

  // Cache the final letterboxed rectangle for UI-thread consumers
  // (GetLastGuestOutputPaintRect). Values fit 16 bits comfortably (8K wide is
  // 7680); reached only on the successful path, so degenerate flows keep the
  // previous rectangle.
  last_guest_output_paint_rect_.store(
      uint64_t(uint16_t(int16_t(flow.output_x))) |
          (uint64_t(uint16_t(int16_t(flow.output_y))) << 16) |
          (uint64_t(uint16_t(output_width)) << 32) | (uint64_t(uint16_t(output_height)) << 48),
      std::memory_order_relaxed);

  return flow;
}

void Presenter::ExecuteUIDrawersFromUIThread(UIDrawContext& ui_draw_context) {
  // May be called by the implementations only when requested.
  assert_true(is_in_ui_thread_paint_);
  // Drawers can add or remove drawers (including themselves), need to ensure
  // iterator validity in this case.
  assert_false(is_executing_ui_drawers_);
  ui_draw_next_iterator_ = ui_drawers_.begin();
  is_executing_ui_drawers_ = true;
  while (ui_draw_next_iterator_ != ui_drawers_.end()) {
    // The current iterator may be invalidated, and ui_draw_next_iterator_ may
    // be changed, during the execution of the drawer if the list of the drawers
    // is modified by it - don't assume that after the call
    // ui_draw_next_iterator_ will be the same as
    // std::next(ui_draw_next_iterator_) before it.
    auto it_current = ui_draw_next_iterator_++;
    // Don't draw twice if already drawn in this frame (may happen if the Z
    // order of a drawer was increased from below the current one to above it by
    // one of the drawers).
    if (it_current->second.last_draw != ui_draw_current_) {
      ui_draw_current_z_order_ = it_current->first;
      it_current->second.last_draw = ui_draw_current_;
      it_current->second.drawer->Draw(ui_draw_context);
    }
  }
  is_executing_ui_drawers_ = false;
  ++ui_draw_current_;
}

void Presenter::SetPaintModeFromUIThread(PaintMode new_mode) {
  // Can be modified only from the UI thread, so can skip locking if it's the
  // same.
  if (paint_mode_ == new_mode) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(paint_mode_mutex_);
    paint_mode_ = new_mode;
  }
  UpdateUITicksNeededFromUIThread();
}

Presenter::PaintMode Presenter::GetDesiredPaintModeFromUIThread(bool is_paintable) const {
  if (!is_paintable) {
    // The only case when kNone can be returned, for surface connection updates
    // when it's known that the UI thread currently has access to the connection
    // lifecycle.
    return PaintMode::kNone;
  }
  if (!REXCVAR_GET(host_present_from_non_ui_thread)) {
    return PaintMode::kUIThreadOnRequest;
  }
  if (surface_paint_connection_has_implicit_vsync_) {
    // Don't be causing host vertical sync CPU waits in the thread generating
    // the guest output.
    return PaintMode::kUIThreadOnRequest;
  }
  if (!ui_drawers_.empty()) {
    // The UI can be drawn only by the UI thread, and it needs to be drawn -
    // paint in the UI thread.
    return PaintMode::kUIThreadOnRequest;
  }
  // Only the guest output needs to be drawn - let the guest output thread
  // present immediately for a lower latency.
  return PaintMode::kGuestOutputThreadImmediately;
}

void Presenter::DisconnectPaintingFromSurfaceFromUIThread(SurfacePaintConnectionState new_state) {
  assert_false(IsConnectedSurfacePaintConnectionState(new_state));
  if (IsConnectedSurfacePaintConnectionState(surface_paint_connection_state_)) {
    DisconnectPaintingFromSurfaceFromUIThreadImpl();
  }
  surface_paint_connection_state_ = new_state;
  surface_paint_connection_has_implicit_vsync_ = false;
  surface_width_in_paint_connection_ = 0;
  surface_height_in_paint_connection_ = 0;
}

void Presenter::UpdateSurfacePaintConnectionFromUIThread(bool* repaint_needed_out,
                                                         bool update_paint_mode_to_desired) {
  assert_not_null(surface_);

  // Validate that painting lifecycle is accessible by the UI thread currently,
  // not given to the guest output thread. The mode can be modified only by
  // the UI thread, so no need to lock the mutex.
  assert_true(paint_mode_ != PaintMode::kGuestOutputThreadImmediately);

  // Initialize repaint_needed_out for failure cases.
  if (repaint_needed_out) {
    *repaint_needed_out = false;
  }

  // If the connection state is kUnconnectedSurfaceReportedUnusable, the
  // implementation has reported that the surface is not usable by the presenter
  // at all, and it's pointless to retry connecting to it.
  if (surface_paint_connection_state_ !=
      SurfacePaintConnectionState::kUnconnectedSurfaceReportedUnusable) {
    uint32_t surface_width = 0, surface_height = 0;
    bool surface_area_available = surface_->GetSize(surface_width, surface_height);
    if (!surface_area_available) {
      // The surface is currently zero-area (or has become zero-area), try again
      // when it's resized.
      DisconnectPaintingFromSurfaceFromUIThread(
          SurfacePaintConnectionState::kUnconnectedRetryAtStateChange);
    } else {
      bool is_reconnect = IsConnectedSurfacePaintConnectionState(surface_paint_connection_state_);
      bool is_vsync_implicit = false;
      SurfacePaintConnectResult connect_result = ConnectOrReconnectPaintingToSurfaceFromUIThread(
          *surface_, surface_width, surface_height,
          surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable,
          is_vsync_implicit);
      switch (connect_result) {
        case SurfacePaintConnectResult::kSuccess:
          if (repaint_needed_out) {
            *repaint_needed_out = true;
          }
          // Fallthrough to common success handling.
        case SurfacePaintConnectResult::kSuccessUnchanged:
          // Don't know yet what the first result was (success or suboptimal).
          surface_paint_connection_was_optimal_at_successful_paint_ = false;
          surface_paint_connection_state_ = SurfacePaintConnectionState::kConnectedPaintable;
          surface_paint_connection_has_implicit_vsync_ = is_vsync_implicit;
          surface_width_in_paint_connection_ = surface_width;
          surface_height_in_paint_connection_ = surface_height;
          if (!is_reconnect) {
            *repaint_needed_out = true;
          }
          break;
        case SurfacePaintConnectResult::kFailure:
          surface_paint_connection_state_ =
              SurfacePaintConnectionState::kUnconnectedRetryAtStateChange;
          break;
        case SurfacePaintConnectResult::kFailureSurfaceUnusable:
          surface_paint_connection_state_ =
              SurfacePaintConnectionState::kUnconnectedSurfaceReportedUnusable;
          break;
      }
    }
  }

  if (update_paint_mode_to_desired) {
    SetPaintModeFromUIThread(GetDesiredPaintModeFromUIThread(
        surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable));
  }
}

bool Presenter::RequestPaintOrConnectionRecoveryViaWindow(bool force_ui_thread_paint_tick) {
  // Can be called from any thread if an existing window_ is available in it,
  // and it's known to have a Surface that will be the same throughout this
  // call - not doing any checks whether this request can be satisfied
  // theoretically. For safety, check whether the window exists unconditionally.
  assert_not_null(window_);
  assert_not_null(surface_);
  if (force_ui_thread_paint_tick) {
    ForceUIThreadPaintTick();
  }
  if (ui_thread_paint_requested_.exchange(true, std::memory_order_relaxed)) {
    // Invalidation pending already, no need to do it twice.
    return false;
  }
  window_->RequestPaint();
  return true;
}

void Presenter::UpdateSurfaceMonitorFromUIThread(bool old_monitor_potentially_disconnected) {
  // For dropping the monitor when the window is closing and is losing its
  // surface, the existence of `surface_` (which implies that `window_` exists
  // too) must be the condition for a non-null monitor, not just the existence
  // of `window_`.
#if REX_PLATFORM_WIN32
  HMONITOR surface_new_win32_monitor = nullptr;
  if (surface_) {
    HWND hwnd = static_cast<HWND>(window_->GetNativeWindowHandle());
    // The HWND may be non-existent if the window has been closed and destroyed
    // (the HWND, not the rex::ui::Window) already.
    if (hwnd) {
      surface_new_win32_monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    }
  }
  if (old_monitor_potentially_disconnected || surface_win32_monitor_ != surface_new_win32_monitor) {
    surface_win32_monitor_ = surface_new_win32_monitor;
    if (dxgi_ui_tick_factory_ && !dxgi_ui_tick_factory_->IsCurrent()) {
      // If a monitor has been newly connected, it won't appear in the old
      // factory, need to recreate it.
      {
        Microsoft::WRL::ComPtr<IDXGIOutput> old_factory_output_to_release;
        {
          std::scoped_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
          old_factory_output_to_release = std::move(dxgi_ui_tick_output_);
        }
      }
      dxgi_ui_tick_factory_.Reset();
    }
    if (!dxgi_ui_tick_factory_) {
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_ui_tick_factory_)))) {
        REXLOG_ERROR("Presenter: Failed to create a DXGI factory");
      }
    }
    Microsoft::WRL::ComPtr<IDXGIOutput> new_dxgi_output;
    if (dxgi_ui_tick_factory_ && surface_new_win32_monitor) {
      new_dxgi_output =
          GetDXGIOutputForMonitor(dxgi_ui_tick_factory_.Get(), surface_new_win32_monitor);
    }
    // If the adapter was recreated, and the old output was released before its
    // destruction, notifying is still required - the vertical blank wait thread
    // might have entered the condition variable wait already as the output was
    // null.
    bool signal_dxgi_ui_tick_control;
    {
      std::unique_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
      bool dxgi_output_was_null = (dxgi_ui_tick_output_ == nullptr);
      dxgi_ui_tick_output_ = new_dxgi_output;
      signal_dxgi_ui_tick_control =
          dxgi_output_was_null && AreDXGIUITicksWaitable(dxgi_ui_tick_lock);
    }
    if (signal_dxgi_ui_tick_control) {
      dxgi_ui_tick_control_condition_.notify_all();
    }
  }
#endif  // XE_PLATFORM
}

bool Presenter::InSurfaceOnMonitorFromUIThread() const {
  if (!surface_) {
    return false;
  }
#if REX_PLATFORM_WIN32
  return surface_win32_monitor_ != nullptr;
#else
  return true;
#endif  // XE_PLATFORM
}

double Presenter::DisplayRefreshHz() {
  const double period_us = DisplayRefreshPeriodUs();
  return period_us > 0.0 ? 1.0e6 / period_us : 0.0;
}

void Presenter::SetGuestOutputsPerFrame(uint32_t n) {
  g_outputs_per_frame.store(std::max<uint32_t>(1, n), std::memory_order_relaxed);
}

Presenter::PaintResult Presenter::PaintAndPresent(bool execute_ui_drawers) {
  assert_false(execute_ui_drawers && !is_in_ui_thread_paint_);
  assert_true(surface_paint_connection_state_ == SurfacePaintConnectionState::kConnectedPaintable);
  PaintResult result = PaintAndPresentImpl(execute_ui_drawers);
  if (REXCVAR_GET(presenter_paint_cadence_log) &&
      (result == PaintResult::kPresented || result == PaintResult::kPresentedSuboptimal) &&
      g_paint_acquired_new_output.exchange(false, std::memory_order_relaxed)) {
    // When the frames actually go to the swapchain (with a deferred exact frame, later than the
    // guest output refresh that produced them).
    static std::chrono::steady_clock::time_point s_prev{};
    static double s_sum = 0, s_sumsq = 0, s_max = 0, s_jitter_sum = 0, s_last = 0, s_min = 0;
    static uint32_t s_n = 0, s_bins[5] = {};
    const auto now = std::chrono::steady_clock::now();
    if (s_prev.time_since_epoch().count()) {
      const double ms = std::chrono::duration<double, std::milli>(now - s_prev).count();
      s_sum += ms;
      s_sumsq += ms * ms;
      s_max = std::max(s_max, ms);
      if (s_n) {
        s_jitter_sum += std::abs(ms - s_last);
      }
      s_last = ms;
      // < 7.5, 7.5-9 (120 FPS), 9-11, 11-15, 15+ (a shown-once guest frame or a late present).
      ++s_bins[ms < 7.5 ? 0 : ms < 9.0 ? 1 : ms < 11.0 ? 2 : ms < 15.0 ? 3 : 4];
      if (++s_n >= 600) {
        const double avg = s_sum / s_n;
        const double var = std::max(0.0, s_sumsq / s_n - avg * avg);
        REXLOG_INFO(
            "present-paint cadence: avg={:.2f}ms sd={:.2f} jitter={:.3f} max={:.2f} "
            "(600 presents; under7.5:{} 7.5-9:{} 9-11:{} 11-15:{} 15+:{} under{} 9+:{} 11+:{} 15+:{} "
            "min={:.2f})",
            avg, std::sqrt(var), s_jitter_sum / (s_n - 1), s_max, s_bins[0], s_bins[1], s_bins[2],
            s_bins[3], s_bins[4], s_bins[0], s_bins[2] + s_bins[3] + s_bins[4],
            s_bins[3] + s_bins[4], s_bins[4], s_min);
        s_sum = s_sumsq = s_max = s_jitter_sum = s_last = 0;
        s_n = 0;
        s_bins[0] = s_bins[1] = s_bins[2] = s_bins[3] = s_bins[4] = 0;
        s_min = 0;
      } else if (!s_min || ms < s_min) {
        s_min = ms;
      }
    }
    s_prev = now;
  }
  if (REXCVAR_GET(present_cadence_log) &&
      (result == PaintResult::kPresented || result == PaintResult::kPresentedSuboptimal)) {
    // Each present is one display refresh with FIFO: count them per guest frame.
    static uint32_t presents_this_frame = 0;
    static uint32_t histogram[6] = {};
    static uint32_t frames = 0;
    ++presents_this_frame;
    if (g_cadence_new_guest_frame.exchange(false, std::memory_order_relaxed)) {
      if (frames) {  // the previous frame's count ends here (this present shows the new one)
        ++histogram[std::min<uint32_t>(presents_this_frame - 1, 5)];
      }
      presents_this_frame = 1;
      if (++frames > 600) {
        REXLOG_INFO("[present cadence] refreshes per guest frame over 600 frames: 1:{} 2:{} 3:{} "
                    "4:{} 5+:{}",
                    histogram[1], histogram[2], histogram[3], histogram[4], histogram[5]);
        std::fill(std::begin(histogram), std::end(histogram), 0u);
        frames = 1;
      }
    }
  }
  switch (result) {
    case PaintResult::kPresented:
      surface_paint_connection_was_optimal_at_successful_paint_ = true;
      break;
    case PaintResult::kPresentedSuboptimal:
      // Make outdated if previously optimal, now suboptimal, but don't cause
      // the connection to become outdated if it has been suboptimal from the
      // very beginning.
      if (surface_paint_connection_was_optimal_at_successful_paint_) {
        surface_paint_connection_state_ = SurfacePaintConnectionState::kConnectedOutdated;
      }
      break;
    case PaintResult::kNotPresentedConnectionOutdated:
      surface_paint_connection_state_ = SurfacePaintConnectionState::kConnectedOutdated;
      break;
    default:
      // Another issue not directly related to the surface connection.
      break;
  }
  if (guest_output_held_paint_.load(std::memory_order_acquire) && paint_mode_ != PaintMode::kNone) {
    // The held output was due but this paint took an earlier (unpainted) mailbox output first:
    // ask for another paint right away, it will take the held output.
    RequestPaintOrConnectionRecoveryViaWindow(true);
  }
  return result;
}

void Presenter::HandleUIDrawersChangeFromUIThread(bool drawers_were_empty) {
  if (is_in_ui_thread_paint_) {
    // Defer the refresh so no dangerous lifecycle-related changes happen during
    // drawing.
    if (!ui_drawers_.empty()) {
      request_ui_paint_after_current_ui_thread_paint_ = true;
    }
    return;
  }

  if (paint_mode_ == PaintMode::kNone) {
    // Not connected, no point in refreshing (checking a more conservative
    // paint_mode_ because the actual connection state may currently be owned by
    // the guest output thread instead) or in toggling the ownership (the rest
    // of the function can assume it's not kNone).
    return;
  }

  if (ui_drawers_.empty() != drawers_were_empty) {
    // Require the UI thread to paint if it needs the UI, or let the guest
    // output thread paint immediately if not.
    SetPaintModeFromUIThread(GetDesiredPaintModeFromUIThread(true));
    // Make sure the ticks for limiting the UI frame rate are sent.
    UpdateUITicksNeededFromUIThread();
  }

  // Request painting so the changes to the UI drawer list are reflected as
  // quickly as possible.
  // RequestUIPaintFromUIThread is not enough, because a paint request is also
  // needed if disabling the UI, to force paint a frame without the UI as soon
  // as possible - it can't be dropped if ui_drawers_ is empty.
  // The coarse painting availability (and thus the availability of `window_`,
  // which is required for the paint mode to be anything else than kNone) has
  // already been checked above.
  ForceUIThreadPaintTick();
  window_->RequestPaint();
}

void Presenter::UpdateUITicksNeededFromUIThread() {
#if REX_PLATFORM_WIN32
  bool new_needed = AreUITicksNeededFromUIThread();
  if (dxgi_ui_ticks_needed_ == new_needed) {
    return;
  }
  bool signal_dxgi_ui_tick_control;
  {
    std::unique_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
    dxgi_ui_ticks_needed_ = new_needed;
    signal_dxgi_ui_tick_control = AreDXGIUITicksWaitable(dxgi_ui_tick_lock);
  }
  if (signal_dxgi_ui_tick_control) {
    dxgi_ui_tick_control_condition_.notify_all();
  }
#endif
}

void Presenter::WaitForUITickFromUIThread() {
#if REX_PLATFORM_WIN32
  if (!AreUITicksNeededFromUIThread()) {
    return;
  }
  std::unique_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
  uint64_t last_vblank_before_wait = dxgi_ui_tick_last_vblank_;
  while (true) {
    // Guest output present requests should interrupt the wait as quickly as
    // possible as they should be fulfilled as early as possible.
    if (dxgi_ui_tick_force_requested_) {
      dxgi_ui_tick_force_requested_ = false;
      return;
    }
    if (!AreDXGIUITicksWaitable(dxgi_ui_tick_lock)) {
      return;
    }
    if (dxgi_ui_tick_last_vblank_ > dxgi_ui_tick_last_draw_) {
      // If there have been multiple vblanks during the wait for some reason,
      // next time draw the UI immediately.
      dxgi_ui_tick_last_draw_ =
          std::min(last_vblank_before_wait + uint64_t(1), dxgi_ui_tick_last_vblank_);
      return;
    }
    dxgi_ui_tick_signal_condition_.wait(dxgi_ui_tick_lock);
  }
#else
  // No vblank tick source here: without one, UI drawers that request a repaint after every paint
  // (common) made the UI thread re-present as fast as the present mode allows - on the Steam Deck
  // natively, ~half a core and GPU time taken from the emulation. Space UI paints by a display
  // refresh period instead; guest output presents still force an immediate paint.
  if (!AreUITicksNeededFromUIThread() || REXCVAR_GET(ui_tick_rate_hz) <= 0) {
    return;
  }
  if (ui_tick_force_requested_.exchange(false, std::memory_order_relaxed)) {
    return;
  }
  const auto period = std::chrono::microseconds(1000000 / REXCVAR_GET(ui_tick_rate_hz));
  const auto now = std::chrono::steady_clock::now();
  if (now - ui_tick_last_paint_ < period) {
    std::this_thread::sleep_for(period - (now - ui_tick_last_paint_));
  }
  ui_tick_last_paint_ = std::chrono::steady_clock::now();
#endif  // XE_PLATFORM
}

void Presenter::ForceUIThreadPaintTick() {
#if REX_PLATFORM_WIN32
  std::scoped_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
  dxgi_ui_tick_force_requested_ = true;
#else
  ui_tick_force_requested_.store(true, std::memory_order_relaxed);
#endif  // XE_PLATFORM
}

#if REX_PLATFORM_WIN32
Microsoft::WRL::ComPtr<IDXGIOutput> Presenter::GetDXGIOutputForMonitor(IDXGIFactory1* factory,
                                                                       HMONITOR monitor) {
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  for (UINT adapter_index = 0;
       SUCCEEDED(factory->EnumAdapters(adapter_index, adapter.ReleaseAndGetAddressOf()));
       ++adapter_index) {
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    for (UINT output_index = 0; SUCCEEDED(adapter->EnumOutputs(output_index, &output));
         ++output_index) {
      DXGI_OUTPUT_DESC output_desc;
      if (SUCCEEDED(output->GetDesc(&output_desc)) && output_desc.Monitor == monitor) {
        return std::move(output);
      }
    }
  }
  return nullptr;
}

void Presenter::DXGIUITickThread() {
  std::unique_lock<std::mutex> dxgi_ui_tick_lock(dxgi_ui_tick_mutex_);
  while (true) {
    if (dxgi_ui_tick_thread_shutdown_) {
      return;
    }
    if (!AreDXGIUITicksWaitable(dxgi_ui_tick_lock)) {
      dxgi_ui_tick_control_condition_.wait(dxgi_ui_tick_lock);
      continue;
    }
    // Wait for vertical blank, with the mutex unlocked (holding a new reference
    // to the current output while it's happening) so subscribers can still do
    // early-out checks.
    bool wait_succeeded;
    if (REXCVAR_GET(dxgi_ui_tick_timer)) {
      // Tick from a high-resolution timer at the display's refresh rate, deadline-based so it
      // doesn't drift, instead of IDXGIOutput::WaitForVBlank. Under Wine / Proton WaitForVBlank is
      // itself emulated with timer polling and kept this thread at ~40% of a core on the Steam Deck.
      Microsoft::WRL::ComPtr<IDXGIOutput> dxgi_output = dxgi_ui_tick_output_;
      dxgi_ui_tick_lock.unlock();
      static thread_local HANDLE timer = CreateWaitableTimerExW(
          nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      static thread_local std::chrono::steady_clock::time_point deadline;
      static thread_local int refresh_hz = 0;
      static thread_local std::chrono::steady_clock::time_point refresh_read;
      auto now = std::chrono::steady_clock::now();
      if (!refresh_hz || now - refresh_read > std::chrono::seconds(2)) {
        refresh_read = now;
        refresh_hz = 60;
        DXGI_OUTPUT_DESC desc;
        MONITORINFOEXW monitor_info = {};
        monitor_info.cbSize = sizeof(monitor_info);
        DEVMODEW mode = {};
        mode.dmSize = sizeof(mode);
        if (SUCCEEDED(dxgi_output->GetDesc(&desc)) &&
            GetMonitorInfoW(desc.Monitor, &monitor_info) &&
            EnumDisplaySettingsW(monitor_info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
            mode.dmDisplayFrequency >= 24 && mode.dmDisplayFrequency <= 500) {
          refresh_hz = int(mode.dmDisplayFrequency);
        }
      }
      const auto period = std::chrono::nanoseconds(1000000000 / refresh_hz);
      deadline += period;
      if (deadline < now || deadline > now + 2 * period) {
        deadline = now + period;  // first tick, or fell behind / clock jump: resynchronize
      }
      const auto remaining =
          std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
      LARGE_INTEGER due;
      due.QuadPart = -std::max<int64_t>(remaining / 100, 1);  // relative, 100 ns units
      if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
      } else {
        std::this_thread::sleep_for(deadline - now);
      }
      wait_succeeded = true;
    } else {
      Microsoft::WRL::ComPtr<IDXGIOutput> dxgi_output = dxgi_ui_tick_output_;
      dxgi_ui_tick_lock.unlock();
      wait_succeeded = SUCCEEDED(dxgi_ui_tick_output_->WaitForVBlank());
      // Some implementations return early instead of blocking until the vertical blank (Wine /
      // Proton on the Steam Deck: this loop kept a thread busy and woke the UI thread far more often
      // than the display refreshes). Keep ticks at least 90% of a refresh period apart; a real
      // blocking wait already is, so it's unaffected.
      static thread_local std::chrono::steady_clock::time_point last_tick;
      const auto now = std::chrono::steady_clock::now();
      const auto waited = now - last_tick;
      last_tick = now;
      if (wait_succeeded && REXCVAR_GET(dxgi_ui_tick_limit)) {
        // The display's refresh rate, re-read every ~2 s (the query itself isn't free under Wine).
        static thread_local int refresh_hz = 0;
        static thread_local std::chrono::steady_clock::time_point refresh_read;
        if (!refresh_hz || now - refresh_read > std::chrono::seconds(2)) {
          refresh_read = now;
          refresh_hz = 60;
          DXGI_OUTPUT_DESC desc;
          MONITORINFOEXW monitor_info = {};
          monitor_info.cbSize = sizeof(monitor_info);
          DEVMODEW mode = {};
          mode.dmSize = sizeof(mode);
          if (SUCCEEDED(dxgi_output->GetDesc(&desc)) &&
              GetMonitorInfoW(desc.Monitor, &monitor_info) &&
              EnumDisplaySettingsW(monitor_info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
              mode.dmDisplayFrequency >= 24 && mode.dmDisplayFrequency <= 500) {
            refresh_hz = int(mode.dmDisplayFrequency);
          }
        }
        const auto min_interval = std::chrono::microseconds(900000 / refresh_hz);
        if (waited < min_interval) {
          std::this_thread::sleep_for(min_interval - waited);
          last_tick = std::chrono::steady_clock::now();
        }
      }
    }
    dxgi_ui_tick_lock.lock();
    if (wait_succeeded) {
      ++dxgi_ui_tick_last_vblank_;
    } else {
      // Lost the ability to wait for a vertical blank on this output, notify
      // the waiting threads, and wait for a new one.
      dxgi_ui_tick_output_.Reset();
    }
    dxgi_ui_tick_signal_condition_.notify_all();
  }
}
#endif  // XE_PLATFORM

}  // namespace ui
}  // namespace rex
