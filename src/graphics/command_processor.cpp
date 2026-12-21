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
#include <unordered_map>
#include <thread>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <string_view>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include <rex/platform.h>
#if REX_PLATFORM_LINUX
#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/perf/counter.h>
#include <rex/chrono/clock.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/graphics_system.h>
#include <rex/ui/flags.h>
#include <rex/ui/presenter.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/sampler_info.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/thread.h>

REXCVAR_DEFINE_BOOL(vsync, false, "GPU", "Enable vertical sync");
REXCVAR_DEFINE_BOOL(gpu_batch_type0_writes, true, "GPU",
                    "Type-0 packets that write a run of registers go through WriteRegistersFromMem (the "
                    "backend's batched path: shader constants copied at once, one invalidation per run) "
                    "instead of one WriteRegister call per register");
REXCVAR_DEFINE_BOOL(frame_interpolation, false, "GPU",
                    "Twice the frames on the display at the game's own speed: each guest frame is drawn "
                    "again, first halfway between it and the frame before (its shader constants "
                    "blended: cameras, characters' bones, objects), then as it is. Needs a display of "
                    "twice the game's rate (120 Hz and up for a 60 FPS game); adds half a frame of delay");
REXCVAR_DEFINE_INT32(frame_interpolation_min_match, 80, "GPU",
                     "Frame interpolation: share of a frame's draws (%) that must match the previous "
                     "frame's for the in-between frame to be drawn (else the frame is shown once)");
REXCVAR_DEFINE_INT32(frame_interpolation_max_cut, 60, "GPU",
                     "Frame interpolation: share of matched draws (%) whose constants jump (a camera "
                     "cut) above which no in-between frame is drawn");
REXCVAR_DEFINE_BOOL(frame_interpolation_frozen_draw_data, true, "GPU",
                    "Frame interpolation: replays draw the frame's own vertex and index data (the host copy as "
                    "the frame left it), not what the CPU has written there since (long thin triangles)");
REXCVAR_DEFINE_BOOL(frame_interpolation_exact, false, "GPU/Debug",
                    "Frame interpolation check: the in-between frame is the frame itself (no blend), to "
                    "check that a replay draws the same picture");
REXCVAR_DEFINE_BOOL(frame_interpolation_even_presents, false, "GPU",
                    "Frame interpolation: the exact frame is presented half a guest frame after the "
                    "in-between one was presented (not half a guest frame after the guest's swap, which "
                    "is early by the in-between replay's time), and the wait is half a whole guest frame "
                    "of the video mode's rate, so a late frame does not stretch it further: the two "
                    "presents of a guest frame are evenly spaced at the game's rate");
REXCVAR_DEFINE_BOOL(frame_interpolation_deferred_present, true, "GPU",
                    "Frame interpolation: the presenter paints the exact frame when it is due (half a "
                    "guest frame after the in-between frame was presented) on its own present thread; "
                    "the GPU command processor does not wait, so the guest's frame time does not "
                    "include the wait for the second present (implies frame_interpolation_even_presents; "
                    "false = wait in the command processor, which in gameplay slows the game down). "
                    "Needs a backend that forwards the present time (Vulkan)");
REXCVAR_DEFINE_BOOL(frame_interpolation_capture_exact, true, "GPU",
                    "Frame interpolation: capture the exact frame (the guest's own draws) into the "
                    "presenter's held output before replaying the in-between frame, and replay only the "
                    "in-between frame (two frames drawn per guest frame instead of three; cuts GPU work "
                    "by a third). False restores the two-replay flow");
REXCVAR_DEFINE_INT32(frame_interpolation_debug_draws, 0, "GPU/Debug",
                     "Research: log the constant changes of the next N draws of the frame being blended "
                     "(matched draws only): register, previous and current value")
    .range(0, 100000);
REXCVAR_DEFINE_INT32(frame_interpolation_log, 0, "GPU/Debug",
                     "Frame interpolation: log the next N frames (draws, matches, blended constants, times)");
REXCVAR_DEFINE_BOOL(frame_interpolation_debug_match, false, "GPU/Debug",
                    "Research: log every matched unique draw's match (previous draw, bucket size, path, "
                    "changed constants, relative and absolute change, jumps)");
REXCVAR_DEFINE_INT32(frame_interpolation_blend_scope, 0, "GPU/Debug",
                     "Research: 0 blend all matched draws, 1 blend only draws with <= 128 constant writes, "
                     "2 blend only draws with > 128 constant writes");
REXCVAR_DEFINE_STRING(frame_interpolation_debug_dump_ps, "", "GPU/Debug",
                      "Research: log every changed vertex constant (previous, current, blended, whether "
                      "a rotation blend replaced it) of matched draws using this pixel shader hash (comma "
                      "separated hex list) in frames dump_from..dump_to");
REXCVAR_DEFINE_INT32(frame_interpolation_debug_dump_from, -1, "GPU/Debug",
                     "Research: first frame for frame_interpolation_debug_dump_ps");
REXCVAR_DEFINE_INT32(frame_interpolation_debug_dump_to, -1, "GPU/Debug",
                     "Research: last frame for frame_interpolation_debug_dump_ps");
REXCVAR_DEFINE_INT32(frame_interpolation_debug_dump_min_w, 0, "GPU/Debug",
                     "Research: frame_interpolation_debug_dump_ps only dumps draws writing at least "
                     "this many constants");
REXCVAR_DEFINE_INT32(frame_interpolation_debug_dump_min_reg, 0, "GPU/Debug",
                     "Research: frame_interpolation_debug_dump_ps only dumps changed constants whose "
                     "register offset from 0x4000 is at least this");
REXCVAR_DEFINE_STRING(frame_interpolation_blend_skip_ps, "", "GPU/Debug",
                      "Research: leave matched draws whose pixel shader hash is in this comma separated "
                      "hex list unblended (exact current frame's constants)");
REXCVAR_DEFINE_STRING(frame_interpolation_bone_only_ps, "", "GPU/Debug",
                      "Research: blend only the leading rotation blocks (and their last column) of "
                      "matched draws whose pixel shader hash is in this comma separated hex list");

REXCVAR_DEFINE_INT32(wait_reg_mem_spin_us, 2000, "GPU",
                     "WAIT_REG_MEM: poll with yields for this long before sleeping between polls "
                     "(0 = always sleep, the old behaviour)");
REXCVAR_DEFINE_INT32(gpu_command_thread_cpu, -1, "GPU",
                     "Linux: pin the GPU command processor thread to this CPU and keep the other "
                     "threads of the process off that CPU's core (-1 = off)");
REXCVAR_DEFINE_INT32(wait_reg_mem_spin_wine_us, 0, "GPU",
                     "wait_reg_mem_spin_us to use under Wine / Proton and on Linux (0 = the same). "
                     "On the Steam Deck a long spin keeps the CPU clock up; on native Windows with "
                     "NVIDIA a long spin made vkQueueSubmit block (40 FPS instead of 60)");
REXCVAR_DEFINE_BOOL(wait_reg_mem_spin_wine_adaptive, false, "GPU",
                    "Use wait_reg_mem_spin_wine_us only for wait_reg_mem_spin_wine_boost_ms after a "
                    "frame took over 20 ms (to pull the CPU clock back up), the normal "
                    "wait_reg_mem_spin_us otherwise")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(wait_reg_mem_spin_wine_boost_ms, 3000, "GPU",
                     "How long a slow frame keeps the long WAIT_REG_MEM spin on (adaptive mode)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(wait_reg_mem_spin_pause, false, "GPU",
                    "WAIT_REG_MEM spin: poll with CPU pause hints instead of OS yields (no kernel "
                    "round trip per poll, less power on the spinning core)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(log_frame_stats, false, "Perf",
                    "Every 2 s, log the guest frame rate measured at guest swaps: average and worst "
                    "frame time, frames over 33.3 ms, and the frontbuffer size. Cheap; for "
                    "performance baselines (perf counters cost ~6% CPU).");
REXCVAR_DEFINE_INT32(log_hitch_ms, 0, "Perf",
                     "With log_frame_stats: log each guest frame longer than this many ms, with its "
                     "length (0 = off; e.g. 40 to find hitches in a game that runs some scenes at 30)")
    .range(0, 10000);

REXCVAR_DEFINE_BOOL(clear_memory_page_state, false, "GPU",
                    "Refresh page-valid state from GPU-written memory at frame end. "
                    "Disable for minor CPU overhead reduction, but may break memory coherency.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(draw_resolution_scaled_texture_offsets, true, "GPU/Shader",
                    "Scale texture offsets with draw resolution");

REXCVAR_DEFINE_BOOL(occlusion_query_enable, true, "GPU", "Enable host occlusion query handling")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(readback_resolve, "none", "GPU",
                      "Controls CPU readback of render-to-texture resolve results.\n"
                      " none: Disable readback (default)\n"
                      " fast: Read previous frame (delayed, copy every frame)\n"
                      " some: Read previous frame (delayed, copy on cache miss)\n"
                      " full: Immediate sync readback (accurate but stalls)\n"
                      " auto: Backend-specific adaptive policy")
    .allowed({"none", "fast", "some", "full", "auto"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_half_pixel_offset, false, "GPU",
                    "When draw resolution scaling is active, sample from the center of each "
                    "scaled block during resolve readback downscale")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(native_render_force_resolve_readback_max_length, 0, "GPU",
                     "When > 0, render-to-texture resolves up to this unscaled byte length are "
                     "read back synchronously into CPU-visible guest memory even when "
                     "readback_resolve is disabled and regardless of gameplay state. Intended "
                     "to be ARMED TEMPORARILY by the app layer around flows where the game "
                     "reads resolved pixels on the CPU (Skate 3 photo grab: "
                     "ScreenshotBackEnd::GrabScreenshot JPEG-encodes a 1152x640 PostFX "
                     "screenshot target from guest memory; without readback the saved photo "
                     "is black). 0 disables (default).")
    .range(0, 16 * 1024 * 1024)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(native_render_targeted_readback_min_interval_ms, 33, "GPU",
                     "Minimum interval between the targeted always-on resolve readbacks "
                     "(the non-gameplay Import-Skater/preview target) in milliseconds. "
                     "Each readback is a synchronous GPU drain plus a multi-megabyte CPU "
                     "copy; menu flows that re-resolve the preview target every frame "
                     "(trick guide demo pages) otherwise saturate the command processor "
                     "with hundreds of drains per second. Skipped copies leave the "
                     "previous CPU-visible contents in place (the consumer is a preview "
                     "image). 0 disables the throttle. Does not affect the app-armed "
                     "photo-grab window.")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(native_render_force_resolve_readback_min_length, 0, "GPU",
                     "Lower bound companion to "
                     "native_render_force_resolve_readback_max_length: when > 0, resolves "
                     "SHORTER than this skip the forced CPU copy (they still execute "
                     "GPU-side). Each forced copy is a synchronous GPU drain; the Skate 3 "
                     "photo-flow compose window uses this to skip the ~18 small per-frame "
                     "resolves (64 KB lightmap pages, postfx aux) that made the window a "
                     "stutter-fest, while still copying the display-card compose. 0 "
                     "disables (default).")
    .range(0, 16 * 1024 * 1024)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(readback_resolve_force_length, 0, "GPU",
                     "When > 0, render-to-texture resolves of exactly this unscaled byte "
                     "length are always read back synchronously into CPU-visible guest "
                     "memory, even when readback_resolve is disabled. For games that "
                     "CPU-read one specific render target (Skate 1 photos JPEG-encode the "
                     "640x360 32bpp target: 983040). Each copy is a synchronous GPU drain, "
                     "so pick a length no framebuffer-sized resolve shares. 0 disables "
                     "(default).")
    .range(0, 16 * 1024 * 1024)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport, false, "GPU",
                    "Enable CPU readback of shader memexport writes for guest memory "
                    "coherency (can reduce correctness issues, but may add GPU/CPU sync cost)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport_fast, true, "GPU",
                    "Use fast double-buffered memexport readback when possible, with "
                    "automatic fallback to full synchronous readback")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(query_occlusion_fake_sample_count, 1000, "GPU",
                     "Fake sample count for occlusion queries")
    .range(1, 100000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(async_shader_compilation, !REX_PLATFORM_MAC, "GPU",
                    "Compile shaders and create pipelines asynchronously in background "
                    "threads. This reduces stutter but may cause brief visual artifacts while "
                    "pipelines are being prepared.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
REXCVAR_DEFINE_BOOL(gpu_cpu_profile, false, "GPU",
                    "Log per-frame CPU time attribution for the GPU emulation thread "
                    "(packet processing, draw stages, submission) every 120 frames")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
#endif

namespace rex::graphics {

using namespace rex::graphics::xenos;

namespace {

ReadbackResolveMode ParseReadbackResolveMode(std::string_view value) {
  if (value == "fast") {
    return ReadbackResolveMode::kFast;
  }
  if (value == "some") {
    return ReadbackResolveMode::kSome;
  }
  if (value == "full") {
    return ReadbackResolveMode::kFull;
  }
  if (value == "auto") {
    return ReadbackResolveMode::kAuto;
  }
  return ReadbackResolveMode::kDisabled;
}

}  // namespace

CommandProcessor::CommandProcessor(GraphicsSystem* graphics_system,
                                   system::KernelState* kernel_state)
    : memory_(graphics_system->memory()),
      kernel_state_(kernel_state),
      graphics_system_(graphics_system),
      register_file_(graphics_system_->register_file()),
      worker_running_(true),
      write_ptr_index_event_(rex::thread::Event::CreateAutoResetEvent(false)),
      write_ptr_index_(0) {
  assert_not_null(write_ptr_index_event_);
}

CommandProcessor::~CommandProcessor() = default;

bool CommandProcessor::Initialize() {
  // Initialize the gamma ramps to their default (linear) values - taken from
  // what games set when starting with the sRGB (return value 1)
  // VdGetCurrentDisplayGamma.
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t value = i * 0x3FF / 0xFF;
    reg::DC_LUT_30_COLOR& gamma_ramp_entry = gamma_ramp_256_entry_table_[i];
    gamma_ramp_entry.color_10_blue = value;
    gamma_ramp_entry.color_10_green = value;
    gamma_ramp_entry.color_10_red = value;
  }
  for (uint32_t i = 0; i < 128; ++i) {
    reg::DC_LUT_PWL_DATA gamma_ramp_entry = {};
    gamma_ramp_entry.base = (i * 0xFFFF / 0x7F) & ~UINT32_C(0x3F);
    gamma_ramp_entry.delta = i < 0x7F ? 0x200 : 0;
    for (uint32_t j = 0; j < 3; ++j) {
      gamma_ramp_pwl_rgb_[i][j] = gamma_ramp_entry;
    }
  }

  worker_running_ = true;
  worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state_, 128 * 1024, 0, [this]() {
        WorkerThreadMain();
        return 0;
      }));
  worker_thread_->set_name("GPU Commands");
  worker_thread_->Create();

  return true;
}

void CommandProcessor::Shutdown() {
  worker_running_ = false;
  write_ptr_index_event_->Set();
  worker_thread_->Wait(0, 0, 0, nullptr);
  worker_thread_.reset();
}

void CommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                               uint32_t title_id, bool blocking) {}

void CommandProcessor::CallInThread(std::function<void()> fn) {
  if (pending_fns_.empty() && system::XThread::IsInThread(worker_thread_.get())) {
    fn();
  } else {
    pending_fns_.push(std::move(fn));
  }
}

void CommandProcessor::ClearCaches() {}

void CommandProcessor::InvalidateGpuMemory() {}

ReadbackResolveMode CommandProcessor::GetReadbackResolveMode(
    bool legacy_readback_resolve_enabled) const {
  ReadbackResolveMode shared_mode = ParseReadbackResolveMode(REXCVAR_GET(readback_resolve));
  bool shared_mode_overrides_legacy = shared_mode != ReadbackResolveMode::kDisabled ||
                                      rex::cvar::HasNonDefaultValue("readback_resolve");
  if (shared_mode_overrides_legacy) {
    return shared_mode;
  }
  return legacy_readback_resolve_enabled ? ReadbackResolveMode::kFast
                                         : ReadbackResolveMode::kDisabled;
}

bool CommandProcessor::IsReadbackMemexportEnabled(bool legacy_backend_flag) const {
  if (legacy_readback_memexport_cvar_name_ &&
      rex::cvar::HasNonDefaultValue(legacy_readback_memexport_cvar_name_)) {
    return legacy_backend_flag;
  }
  return REXCVAR_GET(readback_memexport);
}

void CommandProcessor::SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect) {
  if (swap_post_effect_desired_ == swap_post_effect) {
    return;
  }
  swap_post_effect_desired_ = swap_post_effect;
  CallInThread([this, swap_post_effect]() { swap_post_effect_actual_ = swap_post_effect; });
}

#if REX_PLATFORM_LINUX
namespace {
// gpu_command_thread_cpu: keep every thread of the process except the command processor off the
// command processor's core (CPUs 2k and 2k+1 are SMT siblings on the Steam Deck's Zen 2).
void KeepOtherThreadsOffCommandProcessorCore(int cp_cpu, pid_t cp_tid) {
  const int cpu_count = int(sysconf(_SC_NPROCESSORS_ONLN));
  cpu_set_t others;
  CPU_ZERO(&others);
  for (int i = 0; i < cpu_count; ++i) {
    if (i != cp_cpu && i != (cp_cpu ^ 1)) {
      CPU_SET(i, &others);
    }
  }
  DIR* dir = opendir("/proc/self/task");
  if (!dir) {
    return;
  }
  while (dirent* entry = readdir(dir)) {
    if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
      continue;
    }
    const pid_t tid = pid_t(atoi(entry->d_name));
    if (tid != cp_tid) {
      sched_setaffinity(tid, sizeof(others), &others);
    }
  }
  closedir(dir);
}
}  // namespace
#endif

void CommandProcessor::WorkerThreadMain() {
  if (!SetupContext()) {
    rex::FatalError("Unable to setup command processor internal state");
    return;
  }

#if REX_PLATFORM_LINUX
  // A core of its own for the command processor: at 10 W on the Steam Deck, the missed frames were
  // the same work taking twice as long - the thread preempted, or sharing its core. Pinning it and
  // keeping the other threads off its core cut them from ~10 to ~3 a minute. Re-applied every 5 s so
  // threads created later are moved too. Off on machines with fewer than 4 CPUs.
  const int cp_cpu = REXCVAR_GET(gpu_command_thread_cpu);
  const bool isolate_cp = cp_cpu >= 0 && cp_cpu < int(sysconf(_SC_NPROCESSORS_ONLN)) &&
                          sysconf(_SC_NPROCESSORS_ONLN) >= 4;
  const pid_t cp_tid = pid_t(syscall(SYS_gettid));
  std::chrono::steady_clock::time_point last_isolation{};
  if (isolate_cp) {
    cpu_set_t own;
    CPU_ZERO(&own);
    CPU_SET(cp_cpu, &own);
    if (sched_setaffinity(0, sizeof(own), &own) == 0) {
      REXGPU_INFO("Command processor pinned to CPU {}, other threads kept off its core", cp_cpu);
    }
  }
#endif

  while (worker_running_) {
#if REX_PLATFORM_LINUX
    if (isolate_cp) {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_isolation > std::chrono::seconds(5)) {
        last_isolation = now;
        KeepOtherThreadsOffCommandProcessorCore(cp_cpu, cp_tid);
      }
    }
#endif
    while (!pending_fns_.empty()) {
      auto fn = std::move(pending_fns_.front());
      pending_fns_.pop();
      fn();
    }

    uint32_t write_ptr_index = write_ptr_index_.load();
    if (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index) {
      SCOPE_profile_cpu_i("gpu", "rex::graphics::CommandProcessor::Stall");
      // We've run out of commands to execute.
      // We spin here waiting for new ones, as the overhead of waiting on our
      // event is too high.
      PrepareForWait();
      const auto idle_start = std::chrono::steady_clock::now();
      uint32_t loop_count = 0;
      do {
        // If we spin around too much, revert to a "low-power" state.
        if (loop_count > 500) {
          const int wait_time_ms = 5;
          rex::thread::Wait(write_ptr_index_event_.get(), true,
                            std::chrono::milliseconds(wait_time_ms));
        }

        rex::thread::MaybeYield();
        loop_count++;
        write_ptr_index = write_ptr_index_.load();
      } while (worker_running_ && pending_fns_.empty() &&
               (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index));
      AddWaitStat(WaitStat::kIdleNoCommands,
                  uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - idle_start)
                               .count()));
      ReturnFromWait();
      if (!worker_running_ || !pending_fns_.empty()) {
        continue;
      }
    }
    assert_true(read_ptr_index_ != write_ptr_index);

    // Execute. Note that we handle wraparound transparently.
    read_ptr_index_ = ExecutePrimaryBuffer(read_ptr_index_, write_ptr_index);

    // TODO(benvanik): use reader->Read_update_freq_ and only issue after moving
    //     that many indices.
    if (read_ptr_writeback_ptr_) {
      memory::store_and_swap<uint32_t>(memory_->TranslatePhysical(read_ptr_writeback_ptr_),
                                       read_ptr_index_);
    }

    // FIXME: We're supposed to process the WAIT_UNTIL register at this point,
    // but no games seem to actually use it.
  }

  ShutdownContext();
}

void CommandProcessor::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;

  thread::Fence fence;
  CallInThread([&fence]() {
    fence.Signal();
    thread::Thread::GetCurrentThread()->Suspend();
  });

  fence.Wait();
}

void CommandProcessor::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;

  worker_thread_->thread()->Resume();
}

bool CommandProcessor::Save(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  stream->Write<uint32_t>(primary_buffer_ptr_);
  stream->Write<uint32_t>(primary_buffer_size_);
  stream->Write<uint32_t>(read_ptr_index_);
  stream->Write<uint32_t>(read_ptr_update_freq_);
  stream->Write<uint32_t>(read_ptr_writeback_ptr_);
  stream->Write<uint32_t>(write_ptr_index_.load());

  return true;
}

bool CommandProcessor::Restore(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  primary_buffer_ptr_ = stream->Read<uint32_t>();
  primary_buffer_size_ = stream->Read<uint32_t>();
  read_ptr_index_ = stream->Read<uint32_t>();
  read_ptr_update_freq_ = stream->Read<uint32_t>();
  read_ptr_writeback_ptr_ = stream->Read<uint32_t>();
  write_ptr_index_.store(stream->Read<uint32_t>());

  return true;
}

bool CommandProcessor::SetupContext() {
  return true;
}

void CommandProcessor::ShutdownContext() {}

void CommandProcessor::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  read_ptr_index_ = 0;
  primary_buffer_ptr_ = ptr;
  primary_buffer_size_ = uint32_t(1) << (size_log2 + 3);
}

void CommandProcessor::EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
  // CP_RB_RPTR_ADDR Ring Buffer Read Pointer Address 0x70C
  // ptr = RB_RPTR_ADDR, pointer to write back the address to.
  read_ptr_writeback_ptr_ = ptr;
  // CP_RB_CNTL Ring Buffer Control 0x704
  // block_size = RB_BLKSZ, log2 of number of quadwords read between updates of
  //              the read pointer.
  read_ptr_update_freq_ = uint32_t(1) << block_size_log2 >> 2;
}

void CommandProcessor::UpdateWritePointer(uint32_t value) {
  write_ptr_index_ = value;
  write_ptr_index_event_->Set();
}

uint32_t CommandProcessor::ReadRegisterValue(uint32_t index) const {
  if (index < RegisterFile::kRegisterCount) {
    return register_file_->values[index];
  }
  auto it = extended_register_values_.find(index);
  return it != extended_register_values_.end() ? it->second : 0;
}

void CommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  RegisterFile& regs = *register_file_;
  if (index >= RegisterFile::kRegisterCount) {
    auto [it, inserted] = extended_register_values_.insert_or_assign(index, value);
    (void)it;
    if (inserted) {
      REXGPU_WARN(
          "CommandProcessor::WriteRegister index out of bounds: {} (stored as extended register)",
          index);
    }
    return;
  }

  // Volatile for the WAIT_REG_MEM loop.
  const_cast<volatile uint32_t&>(regs.values[index]) = value;
  // Known registers as a bitset built once: GetRegisterInfo is a switch over the whole register
  // table returning a guarded function-local static, and this runs for every register write
  // (tens of thousands a frame) only to report unknown ones.
  static const std::vector<bool> known_registers = [] {
    std::vector<bool> known(RegisterFile::kRegisterCount);
    for (uint32_t i = 0; i < RegisterFile::kRegisterCount; ++i) {
      known[i] = RegisterFile::GetRegisterInfo(i) != nullptr;
    }
    return known;
  }();
  if (!known_registers[index]) {
    REXGPU_DEBUG("GPU: Write to unknown register ({:04X} = {:08X})", index, value);
  }

  // Scratch register writeback.
  if (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) {
    uint32_t scratch_reg = index - XE_GPU_REG_SCRATCH_REG0;
    if (((1 << scratch_reg) & regs.values[XE_GPU_REG_SCRATCH_UMSK]) && !interp_replaying_) {
      // Enabled - write to address.
      uint32_t scratch_addr = regs.values[XE_GPU_REG_SCRATCH_ADDR];
      uint32_t mem_addr = scratch_addr + (scratch_reg * 4);
      memory::store_and_swap<uint32_t>(memory_->TranslatePhysical(mem_addr), value);
    }
  } else {
    switch (index) {
      // If this is a COHER register, set the dirty flag.
      // This will block the command processor the next time it WAIT_REG_MEMs
      // and allow us to synchronize the memory.
      case XE_GPU_REG_COHER_STATUS_HOST: {
        const_cast<volatile uint32_t&>(regs.values[index]) |= UINT32_C(0x80000000);
      } break;

      case XE_GPU_REG_DC_LUT_RW_INDEX: {
        // Reset the sequential read / write component index (see the M56
        // DC_LUT_SEQ_COLOR documentation).
        gamma_ramp_rw_component_ = 0;
      } break;

      case XE_GPU_REG_DC_LUT_SEQ_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // DC_LUT_SEQ_COLOR is in the red, green, blue order, but the write
        // enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          // Bits 0:5 are hardwired to zero.
          uint32_t gamma_ramp_seq_color = regs.Get<reg::DC_LUT_SEQ_COLOR>().seq_color >> 6;
          switch (gamma_ramp_rw_component_) {
            case 0:
              gamma_ramp_entry.color_10_red = gamma_ramp_seq_color;
              break;
            case 1:
              gamma_ramp_entry.color_10_green = gamma_ramp_seq_color;
              break;
            case 2:
              gamma_ramp_entry.color_10_blue = gamma_ramp_seq_color;
              break;
          }
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          ++new_gamma_ramp_rw_index.rw_index;
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_PWL_DATA: {
        // Should be in the PWL writing mode.
        assert_not_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // Bit 7 of the index is ignored for PWL.
        uint32_t gamma_ramp_rw_index_pwl = gamma_ramp_rw_index.rw_index & 0x7F;
        // DC_LUT_PWL_DATA is likely in the red, green, blue order because
        // DC_LUT_SEQ_COLOR is, but the write enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_PWL_DATA& gamma_ramp_entry =
              gamma_ramp_pwl_rgb_[gamma_ramp_rw_index_pwl][gamma_ramp_rw_component_];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_PWL_DATA>();
          // Bits 0:5 are hardwired to zero.
          gamma_ramp_entry.base = gamma_ramp_value.base & ~UINT32_C(0x3F);
          gamma_ramp_entry.delta = gamma_ramp_value.delta & ~UINT32_C(0x3F);
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          // TODO(Triang3l): Should this increase beyond 7 bits for PWL?
          // Direct3D 9 explicitly sets rw_index to 0x80 after writing the last
          // PWL entry. However, the DC_LUT_RW_INDEX documentation says that for
          // PWL, the bit 7 is ignored.
          new_gamma_ramp_rw_index.rw_index = (gamma_ramp_rw_index.rw_index & ~UINT32_C(0x7F)) |
                                             ((gamma_ramp_rw_index_pwl + 1) & 0x7F);
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRampPWLValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_30_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        uint32_t gamma_ramp_write_enable_mask = regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] & 0b111;
        if (gamma_ramp_write_enable_mask) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_30_COLOR>();
          if (gamma_ramp_write_enable_mask & 0b001) {
            gamma_ramp_entry.color_10_blue = gamma_ramp_value.color_10_blue;
          }
          if (gamma_ramp_write_enable_mask & 0b010) {
            gamma_ramp_entry.color_10_green = gamma_ramp_value.color_10_green;
          }
          if (gamma_ramp_write_enable_mask & 0b100) {
            gamma_ramp_entry.color_10_red = gamma_ramp_value.color_10_red;
          }
        }
        // TODO(Triang3l): Should this reset the component write index? If this
        // increase is assumed to behave like a full DC_LUT_RW_INDEX write, it
        // probably should. Currently this also calls WriteRegister for
        // DC_LUT_RW_INDEX, which resets gamma_ramp_rw_component_ as well.
        gamma_ramp_rw_component_ = 0;
        reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
        ++new_gamma_ramp_rw_index.rw_index;
        WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                      rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        if (gamma_ramp_write_enable_mask) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;
    }
  }
}

void CommandProcessor::WriteRegistersFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  for (uint32_t i = 0; i < num_registers; ++i) {
    uint32_t data = memory::load_and_swap<uint32_t>(base + i);
    WriteRegister(start_index + i, data);
  }
}

void CommandProcessor::WriteRegisterRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                  uint32_t num_registers) {
  if (!num_registers) {
    return;
  }
  memory::RingBuffer::ReadRange range = ring->BeginRead(size_t(num_registers) * sizeof(uint32_t));
  if (range.first_length != 0) {
    uint32_t first_count = uint32_t(range.first_length / sizeof(uint32_t));
    WriteRegistersFromMemInterp(base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
                                first_count);
    base += first_count;
  }
  if (range.second_length != 0) {
    WriteRegistersFromMemInterp(base,
                                reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.second)),
                                uint32_t(range.second_length / sizeof(uint32_t)));
  }
  ring->EndRead(range);
}

void CommandProcessor::WriteALURangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                             uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4000, num_registers);
}

void CommandProcessor::WriteFetchRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                               uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4800, num_registers);
}

void CommandProcessor::WriteBoolRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4900, num_registers);
}

void CommandProcessor::WriteLoopRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4908, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                   uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x2000, num_registers);
}

void CommandProcessor::WriteALURangeFromMem(uint32_t start_index, uint32_t* base,
                                            uint32_t num_registers) {
  WriteRegistersFromMemInterp(start_index + 0x4000, base, num_registers);
}

void CommandProcessor::WriteFetchRangeFromMem(uint32_t start_index, uint32_t* base,
                                              uint32_t num_registers) {
  WriteRegistersFromMemInterp(start_index + 0x4800, base, num_registers);
}

void CommandProcessor::WriteBoolRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMemInterp(start_index + 0x4900, base, num_registers);
}

void CommandProcessor::WriteLoopRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMemInterp(start_index + 0x4908, base, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromMem(uint32_t start_index, uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegistersFromMemInterp(start_index + 0x2000, base, num_registers);
}

void CommandProcessor::MakeCoherent() {
  SCOPE_profile_cpu_f("gpu");

  // Status host often has 0x01000000 or 0x03000000.
  // This is likely toggling VC (vertex cache) or TC (texture cache).
  // Or, it also has a direction in here maybe - there is probably
  // some way to check for dest coherency (what all the COHER_DEST_BASE_*
  // registers are for).
  // Best docs I've found on this are here:
  // https://web.archive.org/web/20160711162346/https://amd-dev.wpengine.netdna-cdn.com/wordpress/media/2013/10/R6xx_R7xx_3D.pdf
  // https://cgit.freedesktop.org/xorg/driver/xf86-video-radeonhd/tree/src/r6xx_accel.c?id=3f8b6eccd9dba116cc4801e7f80ce21a879c67d2#n454

  // Volatile because this may be called from the WAIT_REG_MEM loop.
  volatile uint32_t* regs_volatile = register_file_->values;
  auto status_host = rex::memory::Reinterpret<reg::COHER_STATUS_HOST>(
      uint32_t(regs_volatile[XE_GPU_REG_COHER_STATUS_HOST]));
  uint32_t base_host = regs_volatile[XE_GPU_REG_COHER_BASE_HOST];
  uint32_t size_host = regs_volatile[XE_GPU_REG_COHER_SIZE_HOST];

  if (!status_host.status) {
    return;
  }

  const char* action = "N/A";
  if (status_host.vc_action_ena && status_host.tc_action_ena) {
    action = "VC | TC";
  } else if (status_host.tc_action_ena) {
    action = "TC";
  } else if (status_host.vc_action_ena) {
    action = "VC";
  }

  // TODO(benvanik): notify resource cache of base->size and type.
  REXGPU_TRACE("Make {:08X} -> {:08X} ({}b) coherent, action = {}", base_host,
               base_host + size_host, size_host, action);

  // Mark coherent.
  regs_volatile[XE_GPU_REG_COHER_STATUS_HOST] = 0;
}

void CommandProcessor::PrepareForWait() {}

void CommandProcessor::ReturnFromWait() {}

uint32_t CommandProcessor::ExecutePrimaryBuffer(uint32_t read_index, uint32_t write_index) {
  SCOPE_profile_cpu_f("gpu");
  PROFILE_SCOPE_COUNTER(kCpuPrimaryBufferUs);

  // Execute commands!
  memory::RingBuffer reader(memory_->TranslatePhysical(primary_buffer_ptr_), primary_buffer_size_);
  reader.set_read_offset(read_index * sizeof(uint32_t));
  reader.set_write_offset(write_index * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      // This probably should be fatal - but we're going to continue anyways.
      REXGPU_ERROR("**** PRIMARY RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());

  OnPrimaryBufferEnd();

  return write_index;
}

void CommandProcessor::ExecuteIndirectBuffer(uint32_t ptr, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");
  PROFILE_SCOPE_COUNTER(kCpuIndirectBufferUs);

  // Execute commands!
  memory::RingBuffer reader(memory_->TranslatePhysical(ptr), count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      // Return up a level if we encounter a bad packet.
      REXGPU_ERROR("**** INDIRECT RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());
}

void CommandProcessor::ExecutePacket(uint32_t ptr, uint32_t count) {
  // Execute commands!
  memory::RingBuffer reader(memory_->TranslatePhysical(ptr), count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("**** ExecutePacket: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());
}

bool CommandProcessor::ExecutePacket(memory::RingBuffer* reader) {
  if (!interp_recording_ || interp_replaying_) {
    return ExecutePacketInner(reader);
  }
  // Frame interpolation: copy the packet as it was in memory (indirect buffers record their own
  // packets instead, so the frame's stream has them inlined).
  const size_t start = reader->read_offset();
  const size_t capacity = reader->capacity();
  const uint32_t header = rex::byte_swap(*reinterpret_cast<const uint32_t*>(reader->buffer() + start));
  interp_skip_record_ = false;
  const bool result = ExecutePacketInner(reader);
  const uint32_t opcode = (header >> 8) & 0x7F;
  const bool indirect =
      (header >> 30) == 3 && (opcode == PM4_INDIRECT_BUFFER || opcode == PM4_INDIRECT_BUFFER_PFD);
  if (!indirect && !interp_skip_record_ && interp_recording_) {
    InterpFrame& frame = interp_frames_[interp_current_];
    size_t at = start;
    const size_t end = reader->read_offset();
    while (at != end) {
      frame.stream.push_back(*reinterpret_cast<const uint32_t*>(reader->buffer() + at));
      at += 4;
      if (at >= capacity) {
        at = 0;
      }
    }
  }
  interp_skip_record_ = false;
  return result;
}

bool CommandProcessor::ExecutePacketInner(memory::RingBuffer* reader) {
  const uint32_t packet = reader->ReadAndSwap<uint32_t>();
  const uint32_t packet_type = packet >> 30;
  if (packet == 0) {
    return true;
  }

  if (packet == 0xCDCDCDCD) {
    REXGPU_WARN("GPU packet is CDCDCDCD - probably read uninitialized memory!");
  }

  switch (packet_type) {
    case 0x00:
      return ExecutePacketType0(reader, packet);
    case 0x01:
      return ExecutePacketType1(reader, packet);
    case 0x02:
      return ExecutePacketType2(reader, packet);
    case 0x03:
      return ExecutePacketType3(reader, packet);
    default:
      assert_unhandled_case(packet_type);
      return false;
  }
}

bool CommandProcessor::ExecutePacketType0(memory::RingBuffer* reader, uint32_t packet) {
  // Type-0 packet.
  // Write count registers in sequence to the registers starting at
  // (base_index << 2).

  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType0 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  uint32_t base_index = (packet & 0x7FFF);
  uint32_t write_one_reg = (packet >> 15) & 0x1;
  if (!write_one_reg && count > 1 && REXCVAR_GET(gpu_batch_type0_writes)) {
    // The same registers in the same order; WriteRegistersFromMem falls back to WriteRegister for runs
    // the backend has no batched form of.
    WriteRegisterRangeFromRing(reader, base_index, count);
    return true;
  }
  for (uint32_t m = 0; m < count; m++) {
    uint32_t reg_data = reader->ReadAndSwap<uint32_t>();
    uint32_t target_index = write_one_reg ? base_index : base_index + m;
    WriteRegister(target_index, InterpFilterOne(target_index, reg_data));
  }

  return true;
}

bool CommandProcessor::ExecutePacketType1(memory::RingBuffer* reader, uint32_t packet) {
  // Type-1 packet.
  // Contains two registers of data. Type-0 should be more common.
  uint32_t reg_index_1 = packet & 0x7FF;
  uint32_t reg_index_2 = (packet >> 11) & 0x7FF;
  uint32_t reg_data_1 = reader->ReadAndSwap<uint32_t>();
  uint32_t reg_data_2 = reader->ReadAndSwap<uint32_t>();
  WriteRegister(reg_index_1, InterpFilterOne(reg_index_1, reg_data_1));
  WriteRegister(reg_index_2, InterpFilterOne(reg_index_2, reg_data_2));
  return true;
}

bool CommandProcessor::ExecutePacketType2(memory::RingBuffer* reader, uint32_t packet) {
  // Type-2 packet.
  // No-op. Do nothing.
  return true;
}

bool CommandProcessor::ExecutePacketType3(memory::RingBuffer* reader, uint32_t packet) {
  // Type-3 packet.
  uint32_t opcode = (packet >> 8) & 0x7F;
  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  auto data_start_offset = reader->read_offset();

  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType3 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  current_packet_ptr_ = uint32_t(reader->read_ptr() - 4);

  // & 1 == predicate - when set, we do bin check to see if we should execute
  // the packet. Only type 3 packets are affected.
  // We also skip predicated swaps, as they are never valid (probably?).
  if (packet & 1) {
    bool any_pass = (bin_select_ & bin_mask_) != 0;
    if (!any_pass || opcode == PM4_XE_SWAP) {
      reader->AdvanceRead(count * sizeof(uint32_t));
      return true;
    }
  }

  if (interp_replaying_) {
    switch (opcode) {
      case PM4_ME_INIT:
      case PM4_INTERRUPT:
      case PM4_XE_SWAP:
      case PM4_WAIT_REG_MEM:
      case PM4_REG_TO_MEM:
      case PM4_MEM_WRITE:
      case PM4_COND_WRITE:
      case PM4_EVENT_WRITE_SHD:
      case PM4_EVENT_WRITE_EXT:
      case PM4_EVENT_WRITE_ZPD:
        // A replay draws again; the guest saw these once already.
        reader->AdvanceRead(count * sizeof(uint32_t));
        return true;
      default:
        break;
    }
  }

  bool result = false;
  switch (opcode) {
    case PM4_ME_INIT:
      result = ExecutePacketType3_ME_INIT(reader, packet, count);
      break;
    case PM4_NOP:
      result = ExecutePacketType3_NOP(reader, packet, count);
      break;
    case PM4_INTERRUPT:
      result = ExecutePacketType3_INTERRUPT(reader, packet, count);
      break;
    case PM4_XE_SWAP:
      result = ExecutePacketType3_XE_SWAP(reader, packet, count);
      break;
    case PM4_INDIRECT_BUFFER:
    case PM4_INDIRECT_BUFFER_PFD:
      result = ExecutePacketType3_INDIRECT_BUFFER(reader, packet, count);
      break;
    case PM4_WAIT_REG_MEM:
      result = ExecutePacketType3_WAIT_REG_MEM(reader, packet, count);
      break;
    case PM4_REG_RMW:
      result = ExecutePacketType3_REG_RMW(reader, packet, count);
      break;
    case PM4_REG_TO_MEM:
      result = ExecutePacketType3_REG_TO_MEM(reader, packet, count);
      break;
    case PM4_MEM_WRITE:
      result = ExecutePacketType3_MEM_WRITE(reader, packet, count);
      break;
    case PM4_COND_WRITE:
      result = ExecutePacketType3_COND_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE:
      result = ExecutePacketType3_EVENT_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_SHD:
      result = ExecutePacketType3_EVENT_WRITE_SHD(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_EXT:
      result = ExecutePacketType3_EVENT_WRITE_EXT(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_ZPD:
      result = ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
      break;
    case PM4_DRAW_INDX:
      result = ExecutePacketType3_DRAW_INDX(reader, packet, count);
      break;
    case PM4_DRAW_INDX_2:
      result = ExecutePacketType3_DRAW_INDX_2(reader, packet, count);
      break;
    case PM4_SET_CONSTANT:
      result = ExecutePacketType3_SET_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_CONSTANT2:
      result = ExecutePacketType3_SET_CONSTANT2(reader, packet, count);
      break;
    case PM4_LOAD_ALU_CONSTANT:
      result = ExecutePacketType3_LOAD_ALU_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_SHADER_CONSTANTS:
      result = ExecutePacketType3_SET_SHADER_CONSTANTS(reader, packet, count);
      break;
    case PM4_IM_LOAD:
      result = ExecutePacketType3_IM_LOAD(reader, packet, count);
      break;
    case PM4_IM_LOAD_IMMEDIATE:
      result = ExecutePacketType3_IM_LOAD_IMMEDIATE(reader, packet, count);
      break;
    case PM4_INVALIDATE_STATE:
      result = ExecutePacketType3_INVALIDATE_STATE(reader, packet, count);
      break;
    case PM4_VIZ_QUERY:
      result = ExecutePacketType3_VIZ_QUERY(reader, packet, count);
      break;

    case PM4_SET_BIN_MASK_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_MASK_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_MASK: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_CONTEXT_UPDATE: {
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_DEBUG("GPU context update = {:08X}", value);
      assert_true(value == 0);
      result = true;
      break;
    }
    case PM4_WAIT_FOR_IDLE: {
      // This opcode is used by 5454084E while going / being ingame.
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_INFO("GPU wait for idle = {:08X}", value);
      result = true;
      break;
    }

    default:
      REXGPU_INFO("Unimplemented GPU OPCODE: 0x{:02X}\t\tCOUNT: {}\n", opcode, count);
      assert_always();
      reader->AdvanceRead(count * sizeof(uint32_t));
      break;
  }

  assert_true(reader->read_offset() ==
              (data_start_offset + (count * sizeof(uint32_t))) % reader->capacity());
  return result;
}

bool CommandProcessor::ExecutePacketType3_ME_INIT(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // initialize CP's micro-engine
  me_bin_.clear();
  for (uint32_t i = 0; i < count; i++) {
    me_bin_.push_back(reader->ReadAndSwap<uint32_t>());
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_NOP(memory::RingBuffer* reader, uint32_t packet,
                                              uint32_t count) {
  // skip N 32-bit words to get to the next packet
  // No-op, ignore some data.
  reader->AdvanceRead(count * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // generate interrupt from the command stream
  uint32_t cpu_mask = reader->ReadAndSwap<uint32_t>();
  for (int n = 0; n < 6; n++) {
    if (cpu_mask & (1 << n)) {
      if (graphics_system_) {
        graphics_system_->DispatchInterruptCallback(1, n);
      }
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  {
    static uint64_t last_frame_tick = 0;
    uint64_t now = rex::chrono::Clock::QueryHostTickCount();
    if (last_frame_tick) {
      uint64_t freq = rex::chrono::Clock::QueryHostTickFrequency();
      int64_t dt_us = static_cast<int64_t>((now - last_frame_tick) * 1000000 / freq);
      PROFILE_FRAME_TIME_US(dt_us);
      PROFILE_FPS(freq / (now - last_frame_tick));
    }
    last_frame_tick = now;
  }
#endif
  rex::perf::Profiler::Flip();

  // Xenia-specific VdSwap hook.
  // VdSwap will post this to tell us we need to swap the screen/fire an
  // interrupt.
  // 63 words here, but only the first has any data.
  uint32_t magic = reader->ReadAndSwap<memory::fourcc_t>();
  assert_true(magic == kSwapSignature);

  // TODO(benvanik): only swap frontbuffer ptr.
  uint32_t frontbuffer_ptr = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_width = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_height = reader->ReadAndSwap<uint32_t>();
  reader->AdvanceRead((count - 4) * sizeof(uint32_t));

  {
    // A frame over 20 ms (a missed vblank) switches the long WAIT_REG_MEM spin on for a while; see
    // wait_reg_mem_spin_wine_adaptive.
    const auto now = std::chrono::steady_clock::now();
    if (last_swap_time_.time_since_epoch().count() &&
        now - last_swap_time_ > std::chrono::milliseconds(20)) {
      spin_boost_until_ =
          now + std::chrono::milliseconds(REXCVAR_GET(wait_reg_mem_spin_wine_boost_ms));
    }
    last_swap_time_ = now;
  }

  if (REXCVAR_GET(log_frame_stats)) {
    // Runs on the GPU command processor thread only.
    static uint64_t last_tick = 0, window_start = 0, sum_us = 0, worst_us = 0;
    static uint32_t frames = 0, slow = 0;
    const uint64_t now = rex::chrono::Clock::QueryHostTickCount();
    const uint64_t freq = rex::chrono::Clock::QueryHostTickFrequency();
    if (last_tick) {
      const uint64_t dt_us = (now - last_tick) * 1000000 / freq;
      ++frames;
      sum_us += dt_us;
      worst_us = std::max(worst_us, dt_us);
      if (dt_us > 33333) {
        ++slow;
      }
      // Each frame (swap to swap) longer than log_hitch_ms, with its length: a game that runs some
      // scenes at 30 FPS has 33.4 ms frames there, so ">33ms" alone can't tell hitches apart.
      // Where the GPU thread's time went in that frame: waiting for the guest (wait_reg_mem: a
      // guest-set condition such as vblank; no commands: the game hadn't submitted), or host
      // GPU work (fence, submit).
      if (const int32_t hitch_ms = REXCVAR_GET(log_hitch_ms);
          hitch_ms > 0 && dt_us > uint64_t(hitch_ms) * 1000) {
        auto delta = [](uint32_t i) {
          return (wait_stat_us_[i] - hitch_wait_snapshot_[i]) / 1000.0;
        };
        REXGPU_INFO("[hitch] {:.1f} ms frame: wait_reg_mem {:.1f}, no commands {:.1f}, gpu fence "
                    "{:.1f}, swap {:.1f}, submit {:.1f} ms [replay {:.1f}, queue lock {:.1f}, "
                    "vkQueueSubmit {:.1f}]",
                    dt_us / 1000.0, delta(0), delta(1), delta(2), delta(3), delta(4), delta(5),
                    delta(6), delta(7));
      }
    }
    last_tick = now;
    std::memcpy(hitch_wait_snapshot_, wait_stat_us_, sizeof(hitch_wait_snapshot_));
    if (!window_start) {
      window_start = now;
    }
    if (now - window_start >= 2 * freq && frames) {
      const double seconds = double(now - window_start) / double(freq);
      REXGPU_INFO("[frame stats] {:.1f} fps, avg {:.2f} ms, worst {:.1f} ms, >33ms {}, frontbuffer {}x{}; "
                  "CP waits per frame: wait_reg_mem {:.2f} ms ({:.1f}x), no commands {:.2f} ms "
                  "({:.1f}x), gpu fence {:.2f} ms ({:.1f}x), swap {:.2f} ms, submit {:.2f} ms ({:.1f}x) "
                  "[replay {:.2f}, queue lock {:.2f}, vkQueueSubmit {:.2f}]",
                  frames / seconds, sum_us / 1000.0 / frames, worst_us / 1000.0, slow,
                  frontbuffer_width, frontbuffer_height,
                  wait_stat_us_[0] / 1000.0 / frames, double(wait_stat_n_[0]) / frames,
                  wait_stat_us_[1] / 1000.0 / frames, double(wait_stat_n_[1]) / frames,
                  wait_stat_us_[2] / 1000.0 / frames, double(wait_stat_n_[2]) / frames,
                  wait_stat_us_[3] / 1000.0 / frames, wait_stat_us_[4] / 1000.0 / frames,
                  double(wait_stat_n_[4]) / frames, wait_stat_us_[5] / 1000.0 / frames,
                  wait_stat_us_[6] / 1000.0 / frames, wait_stat_us_[7] / 1000.0 / frames);
      // The host driver holding up submissions (seen on Windows with another program using the GPU:
      // ~35 ms a frame) makes frames miss the vblank, and a game with double-buffered vsync then
      // halves its frame rate. Say so in plain words, at most every 30 s.
      static uint64_t last_blocked_warning = 0;
      const double submit_ms = wait_stat_us_[4] / 1000.0 / frames;
      if (submit_ms > 8.0 && (!last_blocked_warning || now - last_blocked_warning >= 30 * freq)) {
        last_blocked_warning = now;
        REXGPU_WARN(
            "The graphics driver is holding up GPU work ({:.1f} ms a frame), so frames miss 60 FPS "
            "and the game drops to 30. Usually another program using the GPU at the same time, or "
            "an overlay / capture tool hooked into the game.",
            submit_ms);
      }
      for (uint32_t i = 0; i < uint32_t(WaitStat::kCount); ++i) {
        wait_stat_us_[i] = 0;
        hitch_wait_snapshot_[i] = 0;
        wait_stat_n_[i] = 0;
      }
      window_start = now;
      frames = slow = 0;
      sum_us = worst_us = 0;
    }
  }

  {
    PROFILE_SCOPE_COUNTER(kCpuSwapUs);
    ScopedWaitStat swap_stat(WaitStat::kSwap);
    if (!InterpSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height)) {
      IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
    }
  }

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  CpuProfileOnFrameEnd();
#endif

  ++counter_;
  return true;
}

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
void CommandProcessor::CpuProfileOnFrameEnd() {
  namespace cpu_profile = rex::perf::cpu_profile;
  if (!REXCVAR_GET(gpu_cpu_profile)) {
    if (cpu_profile::enabled.load(std::memory_order_relaxed)) {
      cpu_profile::enabled.store(false, std::memory_order_relaxed);
    }
    return;
  }
  const uint64_t now_ticks = cpu_profile::Ticks();
  const std::chrono::steady_clock::time_point now_time = std::chrono::steady_clock::now();
  if (!cpu_profile::enabled.load(std::memory_order_relaxed)) {
    // Newly armed - start accumulating from the next frame.
    cpu_profile::enabled.store(true, std::memory_order_relaxed);
    cpu_profile::Reset();
    cpu_profile_frames_ = 0;
    cpu_profile_window_start_ticks_ = now_ticks;
    cpu_profile_window_start_time_ = now_time;
    REXGPU_INFO("CPU profile armed (gpu_cpu_profile): logging every {} frames",
                kCpuProfileLogFrameInterval);
    return;
  }
  if (++cpu_profile_frames_ < kCpuProfileLogFrameInterval) {
    return;
  }

  // Scope timers record raw TSC ticks; calibrate them against the wall-clock
  // duration of the whole logging window.
  const int64_t window_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                now_time - cpu_profile_window_start_time_)
                                .count();
  const uint64_t window_ticks = now_ticks - cpu_profile_window_start_ticks_;
  const uint32_t frames = cpu_profile_frames_;
  if (window_us > 0 && window_ticks > 0) {
    const double us_per_tick = double(window_us) / double(window_ticks);
    using rex::perf::CounterId;
    auto avg_us = [&](CounterId id) -> uint64_t {
      return uint64_t(double(cpu_profile::slots[size_t(id)].ticks) * us_per_tick) / frames;
    };
    auto avg_count = [&](CounterId id) -> uint64_t {
      return cpu_profile::slots[size_t(id)].count / frames;
    };
    // Nesting: everything below is inside pm4. copy is inside draw (resolves
    // are initiated by draw packets); sub_begin/fence waits happen inside
    // draws; sub_end happens inside swap (frame-ending submission) unless
    // submitting per primary buffer end.
    const uint64_t pm4_us = avg_us(CounterId::kCpuPrimaryBufferUs);
    const uint64_t guest_wait_us = avg_us(CounterId::kCpuGuestWaitUs);
    const uint64_t draw_us = avg_us(CounterId::kDrawStageTotalUs);
    const uint64_t swap_us = avg_us(CounterId::kCpuSwapUs);
    const uint64_t accounted_us = guest_wait_us + draw_us + swap_us;
    REXGPU_INFO(
        "CPU profile (avg us/frame over {} frames): frame={} pm4={} draws={} | draw={} [anlz={} "
        "prim={} xlat={} smp={} rt={} pso={} tex={} fixfn={} sysconst={} bind={} vb={} barrier={} "
        "pre={} subm={}] copy={} ({}x) | sub_begin={} [fence_check={} fence_wait={}] sub_end={} "
        "({}x) [pipe_end={} barriers={} record={} close={} qsubmit={} signal={}] | swap={} "
        "guest_wait={} pm4_other={} | fast_smp={} fast_tex={}",
        frames, window_us / frames, pm4_us, avg_count(CounterId::kDrawStageTotalUs), draw_us,
        avg_us(CounterId::kDrawStageAnalyzeUs), avg_us(CounterId::kDrawStagePrimitiveUs),
        avg_us(CounterId::kDrawStageTranslateUs), avg_us(CounterId::kDrawStageSamplersUs),
        avg_us(CounterId::kDrawStageRenderTargetUs),
        avg_us(CounterId::kDrawStagePipelineUs), avg_us(CounterId::kDrawStageTextureUs),
        avg_us(CounterId::kDrawStageFixedFunctionUs),
        avg_us(CounterId::kDrawStageSystemConstantsUs), avg_us(CounterId::kDrawStageBindingsUs),
        avg_us(CounterId::kDrawStageVertexBuffersUs), avg_us(CounterId::kDrawStageBarriersUs),
        avg_us(CounterId::kDrawStagePreDrawUs), avg_us(CounterId::kDrawStageSubmitUs),
        avg_us(CounterId::kRtResolveUs),
        avg_count(CounterId::kRtResolveUs), avg_us(CounterId::kCpuD3D12BeginSubmissionUs),
        avg_us(CounterId::kCpuD3D12CheckFenceUs), avg_us(CounterId::kCpuD3D12FenceWaitUs),
        avg_us(CounterId::kCpuD3D12EndSubmissionUs), avg_count(CounterId::kCpuD3D12EndSubmissionUs),
        avg_us(CounterId::kCpuD3D12PipelineEndUs), avg_us(CounterId::kCpuD3D12SubmitBarriersUs),
        avg_us(CounterId::kCpuD3D12DeferredExecuteUs),
        avg_us(CounterId::kCpuD3D12CommandListCloseUs),
        avg_us(CounterId::kCpuD3D12ExecuteCommandListsUs), avg_us(CounterId::kCpuD3D12SignalUs),
        swap_us, guest_wait_us, pm4_us > accounted_us ? pm4_us - accounted_us : 0,
        avg_count(CounterId::kDrawSamplerFastPathDraws),
        avg_count(CounterId::kDrawTextureFastPathDraws));
  }
  cpu_profile::Reset();
  cpu_profile_frames_ = 0;
  cpu_profile_window_start_ticks_ = now_ticks;
  cpu_profile_window_start_time_ = now_time;
}
#endif

bool CommandProcessor::ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // indirect buffer dispatch
  uint32_t list_ptr = CpuToGpu(reader->ReadAndSwap<uint32_t>());
  uint32_t list_length = reader->ReadAndSwap<uint32_t>();
  assert_zero(list_length & ~0xFFFFF);
  list_length &= 0xFFFFF;
  ExecuteIndirectBuffer(GpuToCpu(list_ptr), list_length);
  return true;
}

bool CommandProcessor::ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // wait until a register or memory location is a specific value

  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t wait = reader->ReadAndSwap<uint32_t>();

  bool is_memory = (wait_info & 0x10) != 0;

  bool matched = false;
  do {
    uint32_t value = 0;
    if (is_memory) {
      value =
          *reinterpret_cast<uint32_t*>(memory_->TranslatePhysical(poll_reg_addr & ~uint32_t(0x3)));
      value = xenos::GpuSwap(value, static_cast<xenos::Endian>(poll_reg_addr & 0x3));
    } else {
      value = ReadRegisterValue(poll_reg_addr);
      if (poll_reg_addr == XE_GPU_REG_COHER_STATUS_HOST) {
        MakeCoherent();
        value = ReadRegisterValue(poll_reg_addr);
      }
    }
    switch (wait_info & 0x7) {
      case 0x0:  // Never.
        matched = false;
        break;
      case 0x1:  // Less than reference.
        matched = (value & mask) < ref;
        break;
      case 0x2:  // Less than or equal to reference.
        matched = (value & mask) <= ref;
        break;
      case 0x3:  // Equal to reference.
        matched = (value & mask) == ref;
        break;
      case 0x4:  // Not equal to reference.
        matched = (value & mask) != ref;
        break;
      case 0x5:  // Greater than or equal to reference.
        matched = (value & mask) >= ref;
        break;
      case 0x6:  // Greater than reference.
        matched = (value & mask) > ref;
        break;
      case 0x7:  // Always
        matched = true;
        break;
    }
    if (!matched) {
      // Wait. Attributed separately so time spent blocked on guest-side
      // progress isn't read as command processing cost.
      PROFILE_SCOPE_COUNTER(kCpuGuestWaitUs);
      const auto wait_start = std::chrono::steady_clock::now();
      if (!wait_reg_mem_waiting_) {
        wait_reg_mem_waiting_ = true;
        wait_reg_mem_start_ = wait_start;
        // Counted once per wait; the polls below add only their time.
        ++wait_stat_n_[uint32_t(WaitStat::kWaitRegMem)];
      }
      // The real CP polls continuously and continues within microseconds of the value changing.
      // Sleeping (>= 1 ms per poll) left the GPU idle ~1.35 ms per wait; FIFA Street 3 makes ~5
      // such waits a frame. Poll with yields for wait_reg_mem_spin_us, then fall back to sleeping
      // so long waits don't burn a core.
      // The Steam Deck runs either the Windows build under Proton or the native Linux build; both
      // need the long spin there (the CPU clocks cores by activity). Native Windows doesn't.
      static const bool under_wine = rex::thread::IsRunningUnderWine() || REX_PLATFORM_LINUX;
      const bool wine_long_spin =
          under_wine && REXCVAR_GET(wait_reg_mem_spin_wine_us) > 0 &&
          (!REXCVAR_GET(wait_reg_mem_spin_wine_adaptive) || wait_start < spin_boost_until_);
      const int32_t spin_limit_us = wine_long_spin ? REXCVAR_GET(wait_reg_mem_spin_wine_us)
                                                   : REXCVAR_GET(wait_reg_mem_spin_us);
      const bool spin =
          std::chrono::duration_cast<std::chrono::microseconds>(wait_start - wait_reg_mem_start_)
              .count() < spin_limit_us;
      if (wait >= 0x100 && !spin) {
        PrepareForWait();
        if (!REXCVAR_GET(vsync)) {
          // User wants it fast and dangerous.
          rex::thread::MaybeYield();
        } else {
          rex::thread::Sleep(std::chrono::milliseconds(wait / 0x100));
        }
        rex::thread::SyncMemory();
        ReturnFromWait();

        if (!worker_running_) {
          // Short-circuited exit.
          return false;
        }
      } else {
        if (REXCVAR_GET(wait_reg_mem_spin_pause)) {
          // Spin in user mode: the core stays active (on CPUs that clock each core by its activity,
          // like the Steam Deck's, that keeps the clock up) without a kernel round trip per poll,
          // and the pause hint lowers the spinning core's power draw.
#if defined(__x86_64__) || defined(_M_X64)
          for (int i = 0; i < 64; ++i) {
            _mm_pause();
          }
#else
          rex::thread::MaybeYield();
#endif
        } else {
          rex::thread::MaybeYield();
        }
        if (!worker_running_) {
          // Long spins (large wait_reg_mem_spin_us) must still notice shutdown.
          return false;
        }
      }
      wait_stat_us_[uint32_t(WaitStat::kWaitRegMem)] +=
          uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - wait_start)
                       .count());
    }
  } while (!matched);
  wait_reg_mem_waiting_ = false;

  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_RMW(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // register read/modify/write
  // ? (used during shader upload and edram setup)
  uint32_t rmw_info = reader->ReadAndSwap<uint32_t>();
  uint32_t and_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t or_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t value = register_file_->values[rmw_info & 0x1FFF];
  if ((rmw_info >> 31) & 0x1) {
    // & reg
    value &= register_file_->values[and_mask & 0x1FFF];
  } else {
    // & imm
    value &= and_mask;
  }
  if ((rmw_info >> 30) & 0x1) {
    // | reg
    value |= register_file_->values[or_mask & 0x1FFF];
  } else {
    // | imm
    value |= or_mask;
  }
  WriteRegister(rmw_info & 0x1FFF, value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // Copy Register to Memory (?)
  // Count is 2, assuming a Register Addr and a Memory Addr.

  uint32_t reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t mem_addr = reader->ReadAndSwap<uint32_t>();

  uint32_t reg_val = ReadRegisterValue(reg_addr);

  auto endianness = static_cast<xenos::Endian>(mem_addr & 0x3);
  mem_addr &= ~0x3;
  reg_val = GpuSwap(reg_val, endianness);
  memory::store(memory_->TranslatePhysical(mem_addr), reg_val);

  return true;
}

bool CommandProcessor::ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  uint32_t write_addr = reader->ReadAndSwap<uint32_t>();
  for (uint32_t i = 0; i < count - 1; i++) {
    uint32_t write_data = reader->ReadAndSwap<uint32_t>();

    auto endianness = static_cast<xenos::Endian>(write_addr & 0x3);
    auto addr = write_addr & ~0x3;
    write_data = GpuSwap(write_data, endianness);
    memory::store(memory_->TranslatePhysical(addr), write_data);
    write_addr += 4;
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // conditional write to memory or register
  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t write_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t write_data = reader->ReadAndSwap<uint32_t>();
  uint32_t value;
  if (wait_info & 0x10) {
    // Memory.
    auto endianness = static_cast<xenos::Endian>(poll_reg_addr & 0x3);
    poll_reg_addr &= ~0x3;
    value = memory::load<uint32_t>(memory_->TranslatePhysical(poll_reg_addr));
    value = GpuSwap(value, endianness);
  } else {
    // Register.
    value = ReadRegisterValue(poll_reg_addr);
  }
  bool matched = false;
  switch (wait_info & 0x7) {
    case 0x0:  // Never.
      matched = false;
      break;
    case 0x1:  // Less than reference.
      matched = (value & mask) < ref;
      break;
    case 0x2:  // Less than or equal to reference.
      matched = (value & mask) <= ref;
      break;
    case 0x3:  // Equal to reference.
      matched = (value & mask) == ref;
      break;
    case 0x4:  // Not equal to reference.
      matched = (value & mask) != ref;
      break;
    case 0x5:  // Greater than or equal to reference.
      matched = (value & mask) >= ref;
      break;
    case 0x6:  // Greater than reference.
      matched = (value & mask) > ref;
      break;
    case 0x7:  // Always
      matched = true;
      break;
  }
  if (matched) {
    // Write.
    if (wait_info & 0x100) {
      // Memory.
      auto endianness = static_cast<xenos::Endian>(write_reg_addr & 0x3);
      write_reg_addr &= ~0x3;
      write_data = GpuSwap(write_data, endianness);
      memory::store(memory_->TranslatePhysical(write_reg_addr), write_data);
    } else {
      // Register.
      WriteRegister(write_reg_addr, write_data);
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // generate an event that creates a write to memory when completed
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  if (count == 1) {
    // Just an event flag? Where does this write?
  } else {
    // Write to an address.
    assert_always();
    reader->AdvanceRead((count - 1) * sizeof(uint32_t));
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a VS|PS_done event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  uint32_t value = reader->ReadAndSwap<uint32_t>();

  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  uint32_t data_value;
  if ((initiator >> 31) & 0x1) {
    // Write counter (GPU vblank counter?).
    data_value = counter_;
  } else {
    // Write value.
    data_value = value;
  }
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;
  data_value = GpuSwap(data_value, endianness);
  memory::store(memory_->TranslatePhysical(address), data_value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a screen extent event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;

  // Let us hope we can fake this.
  // This callback tells the driver the xy coordinates affected by a previous
  // drawcall.
  // https://www.google.com/patents/US20060055701
  uint16_t extents[] = {
      0 >> 3,                                    // min x
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max x
      0 >> 3,                                    // min y
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max y
      0,                                         // min z
      1,                                         // max z
  };
  assert_true(endianness == xenos::Endian::k8in16);
  memory::copy_and_swap_16_unaligned(memory_->TranslatePhysical(address), extents,
                                     rex::countof(extents));
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // Set by D3D as BE but struct ABI is LE
  const uint32_t kQueryFinished = rex::byte_swap(0xFFFFFEED);
  assert_true(count == 1);
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);

  // Occlusion queries:
  // This command is send on query begin and end.
  // As a workaround report some fixed amount of passed samples.
  auto fake_sample_count = REXCVAR_GET(query_occlusion_fake_sample_count);
  if (fake_sample_count >= 0) {
    auto* pSampleCounts = memory_->TranslatePhysical<xe_gpu_depth_sample_counts*>(
        register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR]);
    if (!pSampleCounts) {
      return true;
    }
    // 0xFFFFFEED is written to this two locations by D3D only on D3DISSUE_END
    // and used to detect a finished query.
    bool is_end_via_z_pass =
        pSampleCounts->ZPass_A == kQueryFinished || pSampleCounts->ZPass_B == kQueryFinished;
    // Older versions of D3D also checks for ZFail (4D5307D5).
    bool is_end_via_z_fail =
        pSampleCounts->ZFail_A == kQueryFinished || pSampleCounts->ZFail_B == kQueryFinished;
    std::memset(pSampleCounts, 0, sizeof(xe_gpu_depth_sample_counts));
    if (is_end_via_z_pass || is_end_via_z_fail) {
      pSampleCounts->ZPass_A = fake_sample_count;
      pSampleCounts->Total_A = fake_sample_count;
    }
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3Draw(memory::RingBuffer* reader, uint32_t packet,
                                              const char* opcode_name, uint32_t viz_query_condition,
                                              uint32_t count_remaining) {
  // if viz_query_condition != 0, this is a conditional draw based on viz query.
  // This ID matches the one issued in PM4_VIZ_QUERY
  // uint32_t viz_id = viz_query_condition & 0x3F;
  // when true, render conditionally based on query result
  // uint32_t viz_use = viz_query_condition & 0x100;

  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("{}: Packet too small, can't read VGT_DRAW_INITIATOR", opcode_name);
    return false;
  }
  reg::VGT_DRAW_INITIATOR vgt_draw_initiator;
  vgt_draw_initiator.value = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  WriteRegister(XE_GPU_REG_VGT_DRAW_INITIATOR, vgt_draw_initiator.value);
  PROFILE_GUEST_DRAW_PACKET();

  bool draw_succeeded = true;
  // TODO(Triang3l): Remove IndexBufferInfo and replace handling of all this
  // with PrimitiveProcessor when the old Vulkan renderer is removed.
  bool is_indexed = false;
  IndexBufferInfo index_buffer_info;
  switch (vgt_draw_initiator.source_select) {
    case xenos::SourceSelect::kDMA: {
      // Indexed draw.
      is_indexed = true;

      // Two separate bounds checks so if there's only one missing register
      // value out of two, one uint32_t will be skipped in the command buffer,
      // not two.
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_BASE", opcode_name);
        return false;
      }
      uint32_t vgt_dma_base = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_BASE, vgt_dma_base);
      reg::VGT_DMA_SIZE vgt_dma_size;
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_SIZE", opcode_name);
        return false;
      }
      vgt_dma_size.value = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_SIZE, vgt_dma_size.value);

      uint32_t index_size_bytes = vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16
                                      ? sizeof(uint16_t)
                                      : sizeof(uint32_t);
      // The base address must already be word-aligned according to the R6xx
      // documentation, but for safety.
      index_buffer_info.guest_base = vgt_dma_base & ~(index_size_bytes - 1);
      index_buffer_info.endianness = vgt_dma_size.swap_mode;
      index_buffer_info.format = vgt_draw_initiator.index_size;
      index_buffer_info.length = vgt_dma_size.num_words * index_size_bytes;
      index_buffer_info.count = vgt_draw_initiator.num_indices;
    } break;
    case xenos::SourceSelect::kImmediate: {
      // TODO(Triang3l): VGT_IMMED_DATA.
      REXGPU_ERROR(
          "{}: Using immediate vertex indices, which are not supported yet. "
          "Report the game to Xenia developers!",
          opcode_name, uint32_t(vgt_draw_initiator.source_select));
      draw_succeeded = false;
      assert_always();
    } break;
    case xenos::SourceSelect::kAutoIndex: {
      // Auto draw.
      index_buffer_info.guest_base = 0;
      index_buffer_info.length = 0;
    } break;
    default: {
      // Invalid source selection.
      draw_succeeded = false;
      assert_unhandled_case(vgt_draw_initiator.source_select);
    } break;
  }

  // Skip to the next command, for example, if there are immediate indexes that
  // we don't support yet.
  reader->AdvanceRead(count_remaining * sizeof(uint32_t));

  if (draw_succeeded) {
    auto viz_query = register_file_->Get<reg::PA_SC_VIZ_QUERY>();
    if (!(viz_query.viz_query_ena && viz_query.kill_pix_post_hi_z)) {
      // TODO(Triang3l): Don't drop the draw call completely if the vertex
      // shader has memexport.
      // TODO(Triang3l || JoelLinn): Handle this properly in the render
      // backends.

      if (interp_recording_ && !interp_replaying_) {
        // Frame interpolation: the draw's identity across frames (shaders, index buffer, count).
        uint64_t key = uint64_t(uintptr_t(active_vertex_shader_)) * 0x9E3779B97F4A7C15ull;
        key ^= uint64_t(uintptr_t(active_pixel_shader_)) * 0xC2B2AE3D27D4EB4Full + (key >> 29);
        key ^= (uint64_t(is_indexed ? index_buffer_info.guest_base : 0) << 20) ^
               (uint64_t(vgt_draw_initiator.num_indices) << 4) ^ uint64_t(vgt_draw_initiator.prim_type);
        InterpFrame& frame = interp_frames_[interp_current_];
        frame.draw_key.push_back(key);
        frame.draw_ps.push_back(active_pixel_shader_ ? active_pixel_shader_->ucode_data_hash() : 0);
        frame.draw_writes.push_back(uint32_t(frame.write_value.size()));
        uint8_t draw_flags = 0;
        const auto interp_modecontrol = register_file_->Get<reg::RB_MODECONTROL>();
        const uint32_t interp_color_mask = register_file_->values[XE_GPU_REG_RB_COLOR_MASK];
        if (interp_modecontrol.edram_mode != xenos::EdramMode::kColorDepth ||
            (interp_color_mask & 0xFFFFu) == 0) {
          draw_flags |= 1;  // depth-only / shadow map draw
        }
        frame.draw_flags.push_back(draw_flags);
      }
      bool major_mode_explicit =
          xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type);
      draw_succeeded = IssueDraw(vgt_draw_initiator.prim_type, vgt_draw_initiator.num_indices,
                                 is_indexed ? &index_buffer_info : nullptr, major_mode_explicit);
      if (!draw_succeeded) {
        auto vgt_output_path_cntl = register_file_->Get<reg::VGT_OUTPUT_PATH_CNTL>();
        auto vgt_hos_cntl = register_file_->Get<reg::VGT_HOS_CNTL>();
        auto rb_modecontrol = register_file_->Get<reg::RB_MODECONTROL>();
        // Log the first 16 failures per EDRAM mode, then every 4096th (empty
        // band resolves of predicated tiling fail by the ten thousand and are
        // harmless).
        static std::atomic<uint32_t> failed_counts[8];
        uint32_t failed_count =
            failed_counts[uint32_t(rb_modecontrol.edram_mode) & 7].fetch_add(1) + 1;
        if (failed_count <= 16 || !(failed_count & 4095))
        REXGPU_ERROR(
            "{}({}, {}, {}): Failed in backend (#{} in this EDRAM mode) "
            "(major_mode={}, explicit_major={}, path_select={}, tess_mode={}, edram_mode={})",
            opcode_name, static_cast<uint32_t>(vgt_draw_initiator.num_indices),
            uint32_t(vgt_draw_initiator.prim_type), uint32_t(vgt_draw_initiator.source_select),
            failed_count, uint32_t(vgt_draw_initiator.major_mode), uint32_t(major_mode_explicit),
            uint32_t(vgt_output_path_cntl.path_select), uint32_t(vgt_hos_cntl.tess_mode),
            uint32_t(rb_modecontrol.edram_mode));
      }
    }
  }

  // If read the packed correctly, but merely couldn't execute it (because of,
  // for instance, features not supported by the host), don't terminate command
  // buffer processing as that would leave rendering in a way more inconsistent
  // state than just a single dropped draw command.
  return true;
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // "initiate fetch of index buffer and draw"
  // Generally used by Xbox 360 Direct3D 9 for kDMA and kAutoIndex sources.
  // With a viz query token as the first one.
  uint32_t count_remaining = count;
  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("PM4_DRAW_INDX: Packet too small, can't read the viz query token");
    return false;
  }
  uint32_t viz_query_condition = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX", viz_query_condition,
                                count_remaining);
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // "draw using supplied indices in packet"
  // Generally used by Xbox 360 Direct3D 9 for kAutoIndex source.
  // No viz query token.
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX_2", 0, count);
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  // load constant into chip and to memory
  // PM4_REG(reg) ((0x4 << 16) | (GSL_HAL_SUBBLOCK_OFFSET(reg)))
  //                                     reg - 0x2000
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  uint32_t count_registers = count - 1;
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromRing(reader, index, count_registers);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromRing(reader, index, count_registers);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromRing(reader, index, count_registers);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromRing(reader, index, count_registers);
      break;
    case 4:  // REGISTERS
      WriteREGISTERSRangeFromRing(reader, index, count_registers);
      break;
    default:
      assert_always();
      reader->AdvanceRead((count - 1) * sizeof(uint32_t));
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader, uint32_t packet,
                                                        uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  // load constants from memory
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  address &= 0x3FFFFFFF;
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t size_dwords = reader->ReadAndSwap<uint32_t>();
  size_dwords &= 0xFFF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  uint32_t* xlat_address = memory_->TranslatePhysical<uint32_t*>(address);
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromMem(index, xlat_address, size_dwords);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 4:  // REGISTERS
      WriteREGISTERSRangeFromMem(index, xlat_address, size_dwords);
      break;
    default:
      assert_always();
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader,
                                                               uint32_t packet, uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (pointer-based)
  uint32_t addr_type = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(addr_type & 0x3);
  uint32_t addr = addr_type & ~0x3;
  uint32_t start_size = reader->ReadAndSwap<uint32_t>();
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords
  assert_true(start == 0);

  auto shader =
      LoadShader(shader_type, addr, memory_->TranslatePhysical<uint32_t*>(addr), size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (code embedded in packet)
  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();
  uint32_t dword1 = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(dword0);
  uint32_t start_size = dword1;
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords
  assert_true(start == 0);
  assert_true(reader->read_count() >= size_dwords * 4);
  assert_true(count - 2 >= size_dwords);
  auto shader = LoadShader(shader_type, uint32_t(reader->read_ptr()),
                           reinterpret_cast<uint32_t*>(reader->read_ptr()), size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  reader->AdvanceRead(size_dwords * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader,
                                                           uint32_t packet, uint32_t count) {
  // selective invalidation of state pointers
  /*uint32_t mask =*/reader->ReadAndSwap<uint32_t>();
  // driver_->InvalidateState(mask);
  return true;
}

bool CommandProcessor::ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // begin/end initiator for viz query extent processing
  // https://www.google.com/patents/US20050195186
  assert_true(count == 1);

  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();

  uint32_t id = dword0 & 0x3F;
  uint32_t end = dword0 & 0x100;
  if (!end) {
    // begin a new viz query @ id
    // On hardware this clears the internal state of the scan converter (which
    // is different to the register)
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_START);
    REXGPU_INFO("Begin viz query ID {:02X}", id);
  } else {
    // end the viz query
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_END);
    REXGPU_INFO("End viz query ID {:02X}", id);
    // The scan converter writes the internal result back to the register here.
    // We just fake it and say it was visible in case it is read back.
    if (id < 32) {
      register_file_->values[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_0] |= uint32_t(1) << id;
    } else {
      register_file_->values[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_1] |= uint32_t(1) << (id - 32);
    }
  }

  return true;
}

// ---- Frame interpolation ------------------------------------------------------------------------

namespace {
constexpr uint32_t kInterpFloatFirst = 0x4000;  // XE_GPU_REG_SHADER_CONSTANT_000_X
constexpr uint32_t kInterpFloatEnd = 0x4800;    // past XE_GPU_REG_SHADER_CONSTANT_511_W
float InterpAsFloat(uint32_t v) {
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
uint32_t InterpAsBits(float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  return v;
}
// Rigid transform blending: at t = 0.5 the plain average of two rotation matrices is scaled by
// cos(angle / 2) toward the origin, so skinned meshes (bone matrices) and their shading normals
// shrink on in-between frames of fast limb / head / torso rotations (the mesh warps and its
// lighting dims). When both 3x3 bases are orthonormal (up to a common uniform scale), blend the
// rotation itself (shortest-arc quaternion interpolation) and the scale linearly instead.
// `a` and `b` are row-major 3x3 bases; returns false (leave the linear blend) for anything that is
// not a proper rotation (shear, non-uniform scale, degenerate values).
bool InterpBlendRotation3x3(const float* a, const float* b, float t, float* out) {
  float ra[9], rb[9];
  float sa = 0.0f, sb = 0.0f;
  for (int r = 0; r < 3; ++r) {
    const float al = std::sqrt(a[r * 3] * a[r * 3] + a[r * 3 + 1] * a[r * 3 + 1] +
                               a[r * 3 + 2] * a[r * 3 + 2]);
    const float bl = std::sqrt(b[r * 3] * b[r * 3] + b[r * 3 + 1] * b[r * 3 + 1] +
                               b[r * 3 + 2] * b[r * 3 + 2]);
    if (!std::isfinite(al) || !std::isfinite(bl) || al < 0.01f || bl < 0.01f) {
      return false;
    }
    sa += al;
    sb += bl;
  }
  sa /= 3.0f;
  sb /= 3.0f;
  for (int r = 0; r < 3; ++r) {
    const float al = std::sqrt(a[r * 3] * a[r * 3] + a[r * 3 + 1] * a[r * 3 + 1] +
                               a[r * 3 + 2] * a[r * 3 + 2]);
    const float bl = std::sqrt(b[r * 3] * b[r * 3] + b[r * 3 + 1] * b[r * 3 + 1] +
                               b[r * 3 + 2] * b[r * 3 + 2]);
    if (std::fabs(al - sa) > sa * 0.12f || std::fabs(bl - sb) > sb * 0.12f) {
      return false;
    }
    for (int c = 0; c < 3; ++c) {
      ra[r * 3 + c] = a[r * 3 + c] / al;
      rb[r * 3 + c] = b[r * 3 + c] / bl;
    }
  }
  auto dot3 = [](const float* x, const float* y) {
    return x[0] * y[0] + x[1] * y[1] + x[2] * y[2];
  };
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      if (std::fabs(dot3(ra + i * 3, ra + j * 3)) > 0.12f ||
          std::fabs(dot3(rb + i * 3, rb + j * 3)) > 0.12f) {
        return false;
      }
    }
  }
  auto det3 = [](const float* m) {
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
           m[2] * (m[3] * m[7] - m[4] * m[6]);
  };
  if (det3(ra) < 0.5f || det3(rb) < 0.5f) {
    return false;
  }
  auto quat_from = [](const float* m, float q[4]) {
    const float m00 = m[0], m01 = m[1], m02 = m[2];
    const float m10 = m[3], m11 = m[4], m12 = m[5];
    const float m20 = m[6], m21 = m[7], m22 = m[8];
    const float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
      const float s = std::sqrt(tr + 1.0f) * 2.0f;
      q[0] = 0.25f * s;
      q[1] = (m21 - m12) / s;
      q[2] = (m02 - m20) / s;
      q[3] = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
      const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
      q[0] = (m21 - m12) / s;
      q[1] = 0.25f * s;
      q[2] = (m01 + m10) / s;
      q[3] = (m02 + m20) / s;
    } else if (m11 > m22) {
      const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
      q[0] = (m02 - m20) / s;
      q[1] = (m01 + m10) / s;
      q[2] = 0.25f * s;
      q[3] = (m12 + m21) / s;
    } else {
      const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
      q[0] = (m10 - m01) / s;
      q[1] = (m02 + m20) / s;
      q[2] = (m12 + m21) / s;
      q[3] = 0.25f * s;
    }
  };
  float qa[4], qb[4];
  quat_from(ra, qa);
  quat_from(rb, qb);
  float d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
  if (d < 0.0f) {
    for (int i = 0; i < 4; ++i) {
      qb[i] = -qb[i];
    }
    d = -d;
  }
  d = std::min(d, 1.0f);
  float q[4];
  if (d > 0.9995f) {
    for (int i = 0; i < 4; ++i) {
      q[i] = qa[i] + (qb[i] - qa[i]) * t;
    }
  } else {
    const float theta = std::acos(d);
    const float s = std::sin(theta);
    const float wa = std::sin((1.0f - t) * theta) / s;
    const float wb = std::sin(t * theta) / s;
    for (int i = 0; i < 4; ++i) {
      q[i] = qa[i] * wa + qb[i] * wb;
    }
  }
  const float ql = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  if (!(ql > 0.0f) || !std::isfinite(ql)) {
    return false;
  }
  const float qi = 1.0f / ql;
  const float x = q[1] * qi, y = q[2] * qi, z = q[3] * qi, w = q[0] * qi;
  const float m[9] = {
      1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w),       2.0f * (x * z + y * w),
      2.0f * (x * y + z * w),       1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w),
      2.0f * (x * z - y * w),       2.0f * (y * z + x * w),       1.0f - 2.0f * (x * x + y * y),
  };
  const float s = sa + (sb - sa) * t;
  for (int i = 0; i < 9; ++i) {
    out[i] = m[i] * s;
  }
  return true;
}
}  // namespace

uint32_t* CommandProcessor::InterpFilterRange(uint32_t start_index, uint32_t* base,
                                              uint32_t num_registers) {
  if ((!interp_recording_ && !interp_replaying_) || start_index >= kInterpFloatEnd ||
      start_index + num_registers <= kInterpFloatFirst) {
    return base;
  }
  if (interp_replaying_) {
    interp_scratch_.assign(base, base + num_registers);
    for (uint32_t i = 0; i < num_registers; ++i) {
      const uint32_t index = start_index + i;
      if (index >= kInterpFloatFirst && index < kInterpFloatEnd && interp_table_ &&
          interp_table_pos_ < interp_table_->size()) {
        interp_scratch_[i] = rex::byte_swap((*interp_table_)[interp_table_pos_++]);
      }
    }
    return interp_scratch_.data();
  }
  InterpFrame& frame = interp_frames_[interp_current_];
  for (uint32_t i = 0; i < num_registers; ++i) {
    const uint32_t index = start_index + i;
    if (index >= kInterpFloatFirst && index < kInterpFloatEnd) {
      frame.write_reg.push_back(uint16_t(index - kInterpFloatFirst));
      frame.write_value.push_back(memory::load_and_swap<uint32_t>(base + i));
    }
  }
  return base;
}

uint32_t CommandProcessor::InterpFilterOne(uint32_t index, uint32_t value) {
  if ((!interp_recording_ && !interp_replaying_) || index < kInterpFloatFirst ||
      index >= kInterpFloatEnd) {
    return value;
  }
  if (interp_replaying_) {
    if (interp_table_ && interp_table_pos_ < interp_table_->size()) {
      return (*interp_table_)[interp_table_pos_++];
    }
    return value;
  }
  InterpFrame& frame = interp_frames_[interp_current_];
  frame.write_reg.push_back(uint16_t(index - kInterpFloatFirst));
  frame.write_value.push_back(value);
  return value;
}

void CommandProcessor::InterpBeginFrame(InterpFrame& frame) {
  frame.Clear();
  frame.regs_start.assign(register_file_->values, register_file_->values + RegisterFile::kRegisterCount);
  frame.bin_mask_start = bin_mask_;
  frame.bin_select_start = bin_select_;
  frame.vs_start = active_vertex_shader_;
  frame.ps_start = active_pixel_shader_;
  frame.started = true;
}

float CommandProcessor::InterpBuildTable(const InterpFrame& prev, const InterpFrame& cur, float t,
                                         std::vector<uint32_t>& table, uint32_t* changed_draws) {
  table = cur.write_value;
  *changed_draws = 0;
  if (!prev.started || cur.draw_key.empty()) {
    return 0.0f;
  }
  // Only vertex shader float constants (c0..c255 -> offset 0x000..0x3FF from 0x4000) hold cameras,
  // transforms and bone matrices. Pixel shader constants (0x400..0x7FF) hold material/lighting/UV
  // params and flags: leave them exact so they neither corrupt shading nor cause false jump cuts.
  constexpr uint16_t kInterpVertexFloatEnd = 0x400;
  // Combine draw_key with write count and register bounds so draws with different constant layouts
  // (e.g. crowd batches vs single-spectator draws sharing a shader) do not steal each other's slots.
  auto make_match_key = [](const InterpFrame& f, uint32_t d) -> uint64_t {
    const uint32_t w0 = d ? f.draw_writes[d - 1] : 0;
    const uint32_t w1 = f.draw_writes[d];
    uint64_t h = f.draw_key[d];
    h ^= uint64_t(w1 - w0) * 0x9E3779B97F4A7C15ULL;
    if (w1 > w0) {
      h ^= (uint64_t(f.write_reg[w0]) << 16) | uint64_t(f.write_reg[w1 - 1]);
      h *= 0xBF58476D1CE4E5B9ULL;
    }
    return h;
  };
  struct MatchBucket {
    std::vector<uint32_t> draws;
    std::vector<uint8_t> used;
    uint32_t cursor = 0;
    uint32_t last_matched_cur = UINT32_MAX;
  };
  std::unordered_map<uint64_t, MatchBucket> prev_draws;
  prev_draws.reserve(prev.draw_key.size());
  for (uint32_t i = 0; i < uint32_t(prev.draw_key.size()); ++i) {
    prev_draws[make_match_key(prev, i)].draws.push_back(i);
  }
  for (auto& kv : prev_draws) {
    kv.second.used.assign(kv.second.draws.size(), 0);
  }
  // Evaluate whether prev draw `pd` and cur draw `d` share the same constant layout and whether
  // their vertex shader constants moved continuously (without a cut/teleport/mismatched object).
  // Skeletal / unique draws use a wider scale floor (30.0) so centimeter-scale bone translations
  // crossing zero (e.g. 6.73 -> 1.44) never falsely trip a cut, while a unit-basis dot check still
  // catches >104 deg rotation flips.
  auto eval_pair = [&](uint32_t pd, uint32_t c0, uint32_t c1, float scale_floor, bool& jumped_out,
                       float& max_rel_out, float& max_abs_out) -> bool {
    const uint32_t p0 = pd ? prev.draw_writes[pd - 1] : 0;
    const uint32_t p1 = prev.draw_writes[pd];
    if (p1 - p0 != c1 - c0 || !std::equal(cur.write_reg.begin() + c0, cur.write_reg.begin() + c1,
                                          prev.write_reg.begin() + p0)) {
      return false;
    }
    bool jumped = false;
    float max_rel = 0.0f;
    float max_abs = 0.0f;
    for (uint32_t w = c0; w < c1; ++w) {
      const uint16_t reg = cur.write_reg[w];
      if (reg >= kInterpVertexFloatEnd) {
        continue;
      }
      const float a = InterpAsFloat(prev.write_value[p0 + (w - c0)]);
      const float b = InterpAsFloat(cur.write_value[w]);
      if (a != b && std::isfinite(a) && std::isfinite(b)) {
        const float abs_diff = std::fabs(b - a);
        if (abs_diff > max_abs) {
          max_abs = abs_diff;
        }
        const float rel = abs_diff / std::max({std::fabs(a), std::fabs(b), scale_floor});
        if (rel > max_rel) {
          max_rel = rel;
        }
        if (rel > 0.5f) {
          jumped = true;
        }
      }
      if ((reg & 3) == 0 && w + 2 < c1 && cur.write_reg[w + 1] == reg + 1 &&
          cur.write_reg[w + 2] == reg + 2) {
        const float ax = a, bx = b;
        const float ay = InterpAsFloat(prev.write_value[p0 + (w + 1 - c0)]);
        const float by = InterpAsFloat(cur.write_value[w + 1]);
        const float az = InterpAsFloat(prev.write_value[p0 + (w + 2 - c0)]);
        const float bz = InterpAsFloat(cur.write_value[w + 2]);
        if (std::isfinite(ax) && std::isfinite(ay) && std::isfinite(az) && std::isfinite(bx) &&
            std::isfinite(by) && std::isfinite(bz)) {
          const float la2 = ax * ax + ay * ay + az * az;
          const float lb2 = bx * bx + by * by + bz * bz;
          if (la2 >= 0.9025f && la2 <= 1.1025f && lb2 >= 0.9025f && lb2 <= 1.1025f) {
            const float dot = ax * bx + ay * by + az * bz;
            if (dot < -0.25f) {
              jumped = true;
              const float flip_rel = 1.0f - dot;
              if (flip_rel > max_rel) {
                max_rel = flip_rel;
              }
            }
          }
        }
      }
    }
    jumped_out = jumped;
    max_rel_out = max_rel;
    max_abs_out = max_abs;
    return true;
  };
  uint32_t matched = 0;
  for (uint32_t d = 0; d < uint32_t(cur.draw_key.size()); ++d) {
    const uint32_t c0 = d ? cur.draw_writes[d - 1] : 0, c1 = cur.draw_writes[d];
    auto it = prev_draws.find(make_match_key(cur, d));
    if (it == prev_draws.end()) {
      continue;
    }
    MatchBucket& bucket = it->second;
    while (bucket.cursor < bucket.draws.size() && bucket.used[bucket.cursor]) {
      ++bucket.cursor;
    }
    if (c1 == c0) {
      if (bucket.cursor < bucket.draws.size()) {
        bucket.used[bucket.cursor++] = 1;
        ++matched;
      }
      continue;
    }
    // Small repeated draws (e.g. hundreds of per-spectator stadium draws with ~48 or ~80 writes
    // each) require tight spatial matching so frustum shifts never cross-blend two spectators in
    // adjacent seats (1-3 m apart can still have rel < 0.5 at large world coordinates). Two- or
    // three-instance objects (props, chairs) keep the in-order cursor match.
    const bool is_multi_instance =
        bucket.draws.size() > 1 &&
        ((c1 - c0) <= 64 || ((c1 - c0) <= 96 && bucket.draws.size() >= 4));
    const float scale_floor = is_multi_instance ? 8.0f : 30.0f;
    uint32_t chosen_idx = UINT32_MAX;
    uint32_t match_path = 0;  // 1 fast cursor, 2 search, 4 cursor fallback
    bool same_layout = false;
    bool jumped = false;
    float best_rel = 1e30f;
    float best_abs = 1e30f;
    // Fast path: check the next unused draw in order.
    if (bucket.cursor < bucket.draws.size()) {
      bool cur_jumped = false;
      float cur_rel = 0.0f;
      float cur_abs = 0.0f;
      if (eval_pair(bucket.draws[bucket.cursor], c0, c1, scale_floor, cur_jumped, cur_rel,
                    cur_abs) &&
          !cur_jumped && (!is_multi_instance || (cur_rel < 0.02f && cur_abs < 8.0f))) {
        chosen_idx = bucket.cursor;
        match_path = 1;
        same_layout = true;
        jumped = false;
        best_rel = cur_rel;
        best_abs = cur_abs;
        bucket.used[bucket.cursor++] = 1;
      }
    }
    // Frustum-shift fallback for repeated keys (e.g. stadium spectators): search unused draws in
    // the bucket for the closest continuous match so an entering/leaving object never mis-pairs
    // subsequent draws or teleports spectators between seats.
    if (chosen_idx == UINT32_MAX && bucket.draws.size() > 1) {
      const uint32_t size = uint32_t(bucket.draws.size());
      const uint32_t lo = size <= 512 ? 0 : (bucket.cursor > 256 ? bucket.cursor - 256 : 0);
      const uint32_t hi = size <= 512 ? size : std::min(size, bucket.cursor + 256);
      for (uint32_t idx = lo; idx < hi; ++idx) {
        if (bucket.used[idx]) {
          continue;
        }
        bool cand_jumped = false;
        float cand_rel = 0.0f;
        float cand_abs = 0.0f;
        if (!eval_pair(bucket.draws[idx], c0, c1, scale_floor, cand_jumped, cand_rel, cand_abs) ||
            cand_jumped) {
          continue;
        }
        if (is_multi_instance && (cand_rel >= 0.12f || cand_abs >= 20.0f)) {
          continue;
        }
        const bool better = is_multi_instance
                                ? (cand_abs < best_abs || (cand_abs == best_abs && cand_rel < best_rel))
                                : (cand_rel < best_rel);
        if (better) {
          chosen_idx = idx;
          match_path = 2;
          same_layout = true;
          jumped = false;
          best_rel = cand_rel;
          best_abs = cand_abs;
          if (best_rel < 0.01f && best_abs < 4.0f) {
            break;
          }
        }
      }
      if (chosen_idx != UINT32_MAX) {
        bucket.used[chosen_idx] = 1;
        if (chosen_idx >= bucket.cursor && chosen_idx - bucket.cursor <= 8) {
          bucket.cursor = chosen_idx + 1;
        }
      }
    }
    // Newly visible multi-instance draw (no continuous match within 20 units): keep its own world
    // transform exact instead of blending across seats, and borrow interpolated shared camera
    // constants from the bucket's last continuously matched draw so it tracks camera pans cleanly.
    if (chosen_idx == UINT32_MAX && is_multi_instance) {
      if (bucket.last_matched_cur != UINT32_MAX) {
        const uint32_t ref_d = bucket.last_matched_cur;
        const uint32_t r0 = ref_d ? cur.draw_writes[ref_d - 1] : 0;
        const uint32_t r1 = cur.draw_writes[ref_d];
        if (r1 - r0 == c1 - c0 && std::equal(cur.write_reg.begin() + c0, cur.write_reg.begin() + c1,
                                             cur.write_reg.begin() + r0)) {
          for (uint32_t w = c0; w < c1; ++w) {
            if (cur.write_reg[w] >= kInterpVertexFloatEnd) {
              continue;
            }
            const uint32_t rw = r0 + (w - c0);
            if (cur.write_value[w] == cur.write_value[rw]) {
              table[w] = table[rw];
            }
          }
        }
        ++matched;
        continue;
      }
      if (bucket.cursor < bucket.draws.size()) {
        ++matched;
        ++*changed_draws;
      }
      continue;
    }
    // No continuous match found: fall back to the cursor candidate so camera cuts are still counted.
    if (chosen_idx == UINT32_MAX) {
      if (bucket.cursor >= bucket.draws.size()) {
        continue;
      }
      chosen_idx = bucket.cursor;
      match_path = 4;
      same_layout =
          eval_pair(bucket.draws[chosen_idx], c0, c1, scale_floor, jumped, best_rel, best_abs);
      if (bucket.draws.size() == 1) {
        bucket.used[bucket.cursor++] = 1;
      }
    }
    ++matched;
    const uint32_t pd = bucket.draws[chosen_idx];
    const uint32_t p0 = pd ? prev.draw_writes[pd - 1] : 0;
    bool dump_want = false;
    {
      const std::string& dump_list = REXCVAR_GET(frame_interpolation_debug_dump_ps);
      if (!dump_list.empty()) {
        const int32_t dump_from = REXCVAR_GET(frame_interpolation_debug_dump_from);
        const int32_t dump_to = REXCVAR_GET(frame_interpolation_debug_dump_to);
        const int32_t frame_no = int32_t(counter_);
        if (frame_no >= dump_from && frame_no <= dump_to &&
            c1 - c0 >= uint32_t(REXCVAR_GET(frame_interpolation_debug_dump_min_w))) {
          const uint64_t ps_hash = d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0);
          if (dump_list == "*") {
            dump_want = true;
          }
          size_t hs = 0;
          while (!dump_want && hs <= dump_list.size()) {
            size_t he = dump_list.find(',', hs);
            if (he == std::string::npos) he = dump_list.size();
            if (std::strtoull(dump_list.substr(hs, he - hs).c_str(), nullptr, 16) == ps_hash) {
              dump_want = true;
              break;
            }
            hs = he + 1;
          }
        }
      }
    }
    if (!same_layout) {
      if (dump_want) {
        REXGPU_INFO("[interp dump] f {} d {} pd {} b {} p {} ps {:016X} w {} layoutfail", counter_, d, pd,
                    bucket.draws.size(), match_path,
                    d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0);
      }
      continue;
    }
    if (REXCVAR_GET(frame_interpolation_debug_match)) {
      uint32_t changed = 0;
      float max_rel = 0.0f, max_abs = 0.0f;
      uint32_t worst_reg = 0;
      float worst_a = 0.0f, worst_b = 0.0f;
      for (uint32_t w = c0; w < c1; ++w) {
        if (cur.write_reg[w] >= kInterpVertexFloatEnd) {
          continue;
        }
        const float a = InterpAsFloat(prev.write_value[p0 + (w - c0)]);
        const float b = InterpAsFloat(cur.write_value[w]);
        if (a != b && std::isfinite(a) && std::isfinite(b)) {
          ++changed;
          const float abs_diff = std::fabs(b - a);
          if (abs_diff > max_abs) {
            max_abs = abs_diff;
          }
          const float rel = abs_diff / std::max({std::fabs(a), std::fabs(b), scale_floor});
          if (rel > max_rel) {
            max_rel = rel;
            worst_reg = uint32_t(cur.write_reg[w]) + kInterpFloatFirst;
            worst_a = a;
            worst_b = b;
          }
        }
      }
      if (changed) {
        const bool crowd_like = bucket.draws.size() > 8 && c1 - c0 <= 96;
        if (!crowd_like || match_path != 1 || max_rel > 0.1f || jumped) {
          REXGPU_INFO(
              "[interp m] f {} d {} pd {} b {} p {} ps {:016X} w {} c {} mr {:.3} ma {:.2} j {} wr r{:03X} {:g}->{:g}",
              counter_, d, pd, bucket.draws.size(), match_path,
              d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0, changed, max_rel,
              max_abs, jumped, worst_reg, worst_a, worst_b);
        }
      }
    }
    if (int32_t left = REXCVAR_GET(frame_interpolation_debug_draws); left > 0) {
      REXCVAR_SET(frame_interpolation_debug_draws, left - 1);
      uint32_t changed = 0;
      float max_rel = 0.0f;
      std::string detail;
      uint32_t worst_reg = 0;
      float worst_a = 0.0f, worst_b = 0.0f;
      for (uint32_t w = c0; w < c1; ++w) {
        if (cur.write_reg[w] >= kInterpVertexFloatEnd) {
          continue;
        }
        const float a = InterpAsFloat(prev.write_value[p0 + (w - c0)]);
        const float b = InterpAsFloat(cur.write_value[w]);
        if (a != b) {
          ++changed;
          const float rel = std::fabs(b - a) / std::max({std::fabs(a), std::fabs(b), scale_floor});
          if (rel > max_rel) {
            max_rel = rel;
            worst_reg = uint32_t(cur.write_reg[w]) + kInterpFloatFirst;
            worst_a = a;
            worst_b = b;
          }
          if (changed <= 8) {
            detail += fmt::format(" r{:03X}({:g}->{:g})", uint32_t(cur.write_reg[w]) + kInterpFloatFirst,
                                  a, b);
          }
        }
      }
      REXGPU_INFO("[interp draw] {} ps {:016X} writes {} changed {} maxrel {:.3} jumped {} worst r{:03X}({:g}->{:g}):{}",
                  d, d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0, changed, max_rel,
                  jumped, worst_reg, worst_a, worst_b, detail);
    }
    if (jumped) {
      if (dump_want) {
        REXGPU_INFO("[interp dump] f {} d {} pd {} b {} p {} ps {:016X} w {} jumped", counter_, d, pd,
                    bucket.draws.size(), match_path,
                    d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0);
      }
      ++*changed_draws;
      continue;
    }
    bool skip_ps = false;
    {
      const std::string& skip_list = REXCVAR_GET(frame_interpolation_blend_skip_ps);
      if (!skip_list.empty()) {
        const uint64_t ps_hash = d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0);
        size_t hs = 0;
        while (!skip_ps && hs <= skip_list.size()) {
          size_t he = skip_list.find(',', hs);
          if (he == std::string::npos) he = skip_list.size();
          if (std::strtoull(skip_list.substr(hs, he - hs).c_str(), nullptr, 16) == ps_hash) {
            skip_ps = true;
            break;
          }
          hs = he + 1;
        }
      }
    }
    if (skip_ps) {
      bucket.last_matched_cur = d;
      continue;
    }
    bool dump_draw = dump_want;
    std::vector<uint8_t> rot_mark;
    if (dump_draw) {
      rot_mark.assign(c1 - c0, 0);
    }
    if (const int32_t scope = REXCVAR_GET(frame_interpolation_blend_scope); scope != 0) {
      const uint32_t nwrites = c1 - c0;
      if ((scope == 1 && nwrites > 128) || (scope == 2 && nwrites <= 128)) {
        continue;
      }
    }
    // Depth-only draws (shadow map render passes) are sampled by the main pass through separate
    // shadow-lookup constants that are not blended the same way as the shadow pass's own light
    // view-projection matrix: blending both shifts the shadows on in-between frames (dark / smeared
    // self-shadowing on the characters). The same happens when a draw re-uploads the whole float
    // constant file (all 512 float4 constants, a state snapshot shared with following draws - the
    // game puts the main pass's shadow / lighting constants there). Blend only the leading bone /
    // skinning matrices of such draws (same pose as the main pass draws); leave light, shadow
    // projection and other constants exact.
    const bool depth_only = d < cur.draw_flags.size() && (cur.draw_flags[d] & 1) != 0;
    const bool full_upload = (c1 - c0) >= (kInterpFloatEnd - kInterpFloatFirst);
    // Leading run of rigid 3x4 rotation blocks (a skeleton's bone palette): skinned draws mix the
    // camera's view-space position with a precomputed shadow-lookup matrix that lives in another
    // draw's constant upload; blending any non-bone constant of a skinned draw makes its shadow
    // lookup drift against the (cur-pose) shadow map and the characters self-shadow on in-between
    // frames (dark / smeared faces). Only the bone matrices are interpolated for them.
    const uint32_t count = c1 - c0;
    std::vector<uint8_t> bone_mark(count, 0);
    uint32_t prefix_blocks = 0;
    {
      static constexpr uint32_t kOff[9] = {0, 1, 2, 4, 5, 6, 8, 9, 10};
      uint32_t i = 0;
      while (i + 11 < count) {
        const uint32_t reg = uint32_t(cur.write_reg[c0 + i]);
        if ((reg & 3) != 0) {
          break;
        }
        bool consecutive = true;
        for (uint32_t k = 0; k < 12; ++k) {
          if (uint32_t(cur.write_reg[c0 + i + k]) != reg + k || reg + k >= kInterpVertexFloatEnd) {
            consecutive = false;
            break;
          }
        }
        if (!consecutive) {
          break;
        }
        float a[9], b[9], out[9];
        for (int k = 0; k < 9; ++k) {
          a[k] = InterpAsFloat(prev.write_value[p0 + i + kOff[k]]);
          b[k] = InterpAsFloat(cur.write_value[c0 + i + kOff[k]]);
        }
        if (!InterpBlendRotation3x3(a, b, t, out)) {
          break;
        }
        for (uint32_t k = 0; k < 12; ++k) {
          bone_mark[i + k] = 1;
        }
        ++prefix_blocks;
        i += 12;
      }
    }
    bool bone_only = depth_only || full_upload || prefix_blocks >= 4;
    if (!bone_only) {
      const std::string& bone_list = REXCVAR_GET(frame_interpolation_bone_only_ps);
      if (!bone_list.empty()) {
        const uint64_t ps_hash = d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0);
        size_t hs = 0;
        while (!bone_only && hs <= bone_list.size()) {
          size_t he = bone_list.find(',', hs);
          if (he == std::string::npos) he = bone_list.size();
          if (std::strtoull(bone_list.substr(hs, he - hs).c_str(), nullptr, 16) == ps_hash) {
            bone_only = true;
            break;
          }
          hs = he + 1;
        }
      }
    }
    for (uint32_t w = c0; w < c1; ++w) {
      if (cur.write_reg[w] >= kInterpVertexFloatEnd) {
        continue;
      }
      if (bone_only && !bone_mark[w - c0]) {
        continue;
      }
      const float a = InterpAsFloat(prev.write_value[p0 + (w - c0)]);
      const float b = InterpAsFloat(cur.write_value[w]);
      if (a == b || !std::isfinite(a) || !std::isfinite(b)) {
        continue;
      }
      table[w] = InterpAsBits(a + (b - a) * t);
    }
    // Replace the linear blend of rigid rotation blocks (bone / object matrices: three rows of
    // float4, or three packed rows of 3 floats) with a proper rotation blend.
    uint32_t rot_candidates = 0, rot_ok = 0;
    if (c1 > c0) {
      const uint32_t count = c1 - c0;
      auto reg_at = [&](uint32_t i) { return uint32_t(cur.write_reg[c0 + i]); };
      auto val_a = [&](uint32_t i) { return InterpAsFloat(prev.write_value[p0 + i]); };
      auto val_b = [&](uint32_t i) { return InterpAsFloat(cur.write_value[c0 + i]); };
      for (uint32_t i = 0; i < count;) {
        if (bone_only && !bone_mark[i]) {
          ++i;
          continue;
        }
        const uint32_t reg = reg_at(i);
        if (reg >= kInterpVertexFloatEnd) {
          ++i;
          continue;
        }
        bool handled = false;
        if ((reg & 3) == 0 && i + 11 < count) {
          bool consecutive = true;
          for (uint32_t k = 0; k < 12; ++k) {
            if (reg_at(i + k) != reg + k || reg + k >= kInterpVertexFloatEnd) {
              consecutive = false;
              break;
            }
          }
          if (consecutive) {
            static constexpr uint32_t kOff[9] = {0, 1, 2, 4, 5, 6, 8, 9, 10};
            float a[9], b[9], out[9];
            for (int k = 0; k < 9; ++k) {
              a[k] = val_a(i + kOff[k]);
              b[k] = val_b(i + kOff[k]);
            }
            ++rot_candidates;
            if (InterpBlendRotation3x3(a, b, t, out)) {
              ++rot_ok;
              for (int k = 0; k < 9; ++k) {
                table[c0 + i + kOff[k]] = InterpAsBits(out[k]);
                if (dump_draw) rot_mark[i + kOff[k]] = 1;
              }
              i += 12;
              handled = true;
            } else if (REXCVAR_GET(frame_interpolation_debug_match)) {
              static int rotf_logs = 400;
              if (rotf_logs > 0) {
                auto row_stats = [](const float* m, float* len, float& max_dot) {
                  float r[3][3];
                  for (int rr = 0; rr < 3; ++rr) {
                    len[rr] = std::sqrt(m[rr * 3] * m[rr * 3] + m[rr * 3 + 1] * m[rr * 3 + 1] +
                                        m[rr * 3 + 2] * m[rr * 3 + 2]);
                    const float inv = len[rr] > 1e-6f ? 1.0f / len[rr] : 0.0f;
                    for (int cc = 0; cc < 3; ++cc) r[rr][cc] = m[rr * 3 + cc] * inv;
                  }
                  max_dot = 0.0f;
                  for (int p = 0; p < 3; ++p) {
                    for (int q = p + 1; q < 3; ++q) {
                      const float d = std::fabs(r[p][0] * r[q][0] + r[p][1] * r[q][1] +
                                                r[p][2] * r[q][2]);
                      if (d > max_dot) max_dot = d;
                    }
                  }
                };
                float la[3], lb[3], da, db;
                row_stats(a, la, da);
                row_stats(b, lb, db);
                auto det3 = [](const float* m) {
                  return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                         m[2] * (m[3] * m[7] - m[4] * m[6]);
                };
                auto norm_det = [](const float* m, const float* len) {
                  float n[9];
                  for (int rr = 0; rr < 3; ++rr) {
                    const float inv = len[rr] > 1e-6f ? 1.0f / len[rr] : 0.0f;
                    for (int cc = 0; cc < 3; ++cc) n[rr * 3 + cc] = m[rr * 3 + cc] * inv;
                  }
                  return n[0] * (n[4] * n[8] - n[5] * n[7]) - n[1] * (n[3] * n[8] - n[5] * n[6]) +
                         n[2] * (n[3] * n[7] - n[4] * n[6]);
                };
                const float detA = norm_det(a, la);
                const float detB = norm_det(b, lb);
                auto plausible = [](const float* len, float max_dot) {
                  const float lo = std::min({len[0], len[1], len[2]});
                  const float hi = std::max({len[0], len[1], len[2]});
                  return lo > 0.5f && hi < 2.0f && max_dot < 0.35f;
                };
                bool same = true;
                for (int k = 0; k < 9; ++k) {
                  if (a[k] != b[k]) { same = false; break; }
                }
                if (!same && detA > 0.2f && detB > 0.2f &&
                    (plausible(la, da) || plausible(lb, db))) {
                  --rotf_logs;
                  REXGPU_INFO(
                      "[interp rotf] f {} d {} ps {:016X} i {} reg r{:03X} la {:.3f} {:.3f} {:.3f} "
                      "lb {:.3f} {:.3f} {:.3f} dotA {:.3f} dotB {:.3f} detA {:.3f} detB {:.3f}",
                      counter_, d, d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), i, reg,
                      la[0], la[1], la[2], lb[0], lb[1], lb[2], da, db, detA, detB);
                }
              }
            }
          }
        }
        if (!handled && i + 8 < count) {
          bool consecutive = true;
          for (uint32_t k = 0; k < 9; ++k) {
            if (reg_at(i + k) != reg + k || reg + k >= kInterpVertexFloatEnd) {
              consecutive = false;
              break;
            }
          }
          if (consecutive) {
            float a[9], b[9], out[9];
            for (int k = 0; k < 9; ++k) {
              a[k] = val_a(i + k);
              b[k] = val_b(i + k);
            }
            ++rot_candidates;
            if (InterpBlendRotation3x3(a, b, t, out)) {
              ++rot_ok;
              for (int k = 0; k < 9; ++k) {
                table[c0 + i + k] = InterpAsBits(out[k]);
                if (dump_draw) rot_mark[i + k] = 1;
              }
              i += 9;
              handled = true;
            }
          }
        }
        if (!handled) {
          ++i;
        }
      }
      if (REXCVAR_GET(frame_interpolation_debug_match) && rot_candidates &&
          (rot_ok || c1 - c0 >= 128)) {
        REXGPU_INFO("[interp rot] f {} d {} ps {:016X} w {} candidates {} ok {}", counter_, d,
                    d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0,
                    rot_candidates, rot_ok);
      }
    }
    if (dump_draw) {
      const uint32_t dump_ps_hash_lo =
          uint32_t(d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0));
      const uint32_t dump_min_reg = uint32_t(REXCVAR_GET(frame_interpolation_debug_dump_min_reg));
      uint32_t dump_marked = 0;
      for (uint8_t m : bone_mark) {
        dump_marked += m;
      }
      REXGPU_INFO("[interp dump] f {} d {} pd {} b {} p {} ps {:016X} w {} rotok {} rotcand {} depth {} "
                  "mark {} begin",
                  counter_, d, pd, bucket.draws.size(), match_path,
                  d < cur.draw_ps.size() ? cur.draw_ps[d] : uint64_t(0), c1 - c0, rot_ok,
                  rot_candidates, depth_only, dump_marked);
      for (uint32_t w = c0; w < c1; ++w) {
        if (cur.write_reg[w] >= kInterpVertexFloatEnd || cur.write_reg[w] < dump_min_reg) {
          continue;
        }
        const float a = InterpAsFloat(prev.write_value[p0 + (w - c0)]);
        const float b = InterpAsFloat(cur.write_value[w]);
        if (a == b) {
          continue;
        }
        REXGPU_INFO("[interp dump] r{:03X} {:g} -> {:g} mid {:g} rot {}", uint32_t(cur.write_reg[w]),
                    a, b, InterpAsFloat(table[w]), uint32_t(rot_mark[w - c0]));
      }
      REXGPU_INFO("[interp dump] f {} d {} ps {:016X} end", counter_, d, uint64_t(dump_ps_hash_lo));
    }
    bucket.last_matched_cur = d;
  }
  return float(matched) / float(cur.draw_key.size());
}

void CommandProcessor::InterpReplay(const InterpFrame& frame, const std::vector<uint32_t>* table) {
  std::memcpy(register_file_->values, frame.regs_start.data(),
              sizeof(uint32_t) * std::min<size_t>(frame.regs_start.size(), RegisterFile::kRegisterCount));
  bin_mask_ = frame.bin_mask_start;
  bin_select_ = frame.bin_select_start;
  active_vertex_shader_ = frame.vs_start;
  active_pixel_shader_ = frame.ps_start;
  OnRegisterFileRestored();
  interp_replaying_ = true;
  interp_table_ = table;
  interp_table_pos_ = 0;
  interp_replay_frame_ = &frame;
  interp_xps_pos_ = 0;
  OnInterpReplay(true);
  if (frame.stream.size() > 1) {
    // The stream ends with one pad dword (InterpSwap): the write offset must stay below the
    // capacity, which RingBuffer would wrap to 0.
    const size_t bytes = (frame.stream.size() - 1) * sizeof(uint32_t);
    memory::RingBuffer reader(reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(frame.stream.data())),
                              frame.stream.size() * sizeof(uint32_t));
    reader.set_write_offset(bytes);
    while (reader.read_count() && reader.read_offset() < bytes) {
      if (!ExecutePacket(&reader)) {
        REXGPU_ERROR("Frame interpolation: a replayed packet failed");
        break;
      }
    }
  }
  if (interp_table_ && interp_table_pos_ != interp_table_->size()) {
    REXGPU_WARN("Frame interpolation: replay consumed {} of {} float constant table entries",
                interp_table_pos_, interp_table_->size());
  }
  OnInterpReplay(false);
  interp_replaying_ = false;
  interp_table_ = nullptr;
  interp_replay_frame_ = nullptr;
}

void CommandProcessor::InterpXpsBeforeUpload(uint32_t start, uint32_t length) {
  interp_xps_live_.clear();
  if (!length || !memory_) {
    return;
  }
  uint8_t* guest = memory_->TranslatePhysical(start);
  if (interp_replaying_) {
    if (!interp_replay_frame_ || interp_xps_pos_ >= interp_replay_frame_->xps.size()) {
      return;
    }
    const InterpFrame::Bytes& saved = interp_replay_frame_->xps[interp_xps_pos_++];
    if (saved.start != start || saved.bytes.size() != length) {
      return;  // not the same upload: leave the live data
    }
    interp_xps_live_.assign(guest, guest + length);
    interp_xps_live_start_ = start;
    std::memcpy(guest, saved.bytes.data(), length);
  } else if (interp_recording_) {
    InterpFrame::Bytes saved;
    saved.start = start;
    saved.bytes.assign(guest, guest + length);
    interp_frames_[interp_current_].xps.push_back(std::move(saved));
  }
}

void CommandProcessor::InterpXpsAfterUpload() {
  if (!interp_xps_live_.empty() && memory_) {
    std::memcpy(memory_->TranslatePhysical(interp_xps_live_start_), interp_xps_live_.data(),
                interp_xps_live_.size());
    interp_xps_live_.clear();
  }
}

bool CommandProcessor::InterpSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                                  uint32_t frontbuffer_height) {
  const auto now = std::chrono::steady_clock::now();
  if (interp_last_swap_.time_since_epoch().count()) {
    const double ms = std::chrono::duration<double, std::milli>(now - interp_last_swap_).count();
    if (ms > 4.0 && ms < 50.0) {
      interp_interval_ms_ += (ms - interp_interval_ms_) * 0.1;
      interp_last_delta_ms_ = ms;
    }
  }
  interp_last_swap_ = now;
  // Twice the frames need a display that shows them: below 100 Hz every second present would wait
  // for a refresh and slow the game (its speed follows its frames, NOTES 23 of Top Spin 3).
  bool enabled = REXCVAR_GET(frame_interpolation);
  if (enabled) {
    static auto last_check = std::chrono::steady_clock::time_point();
    static double hz = 0.0;
    if (now - last_check > std::chrono::seconds(2)) {
      last_check = now;
      hz = ui::Presenter::DisplayRefreshHz();
    }
    if (hz > 0.0 && hz < 100.0) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        REXGPU_WARN("Frame interpolation: off on this {:.0f} Hz display (needs 100 Hz or more)", hz);
      }
      enabled = false;
    }
  }
  if (enabled != interp_presenter_doubled_ && graphics_system_ && graphics_system_->presenter()) {
    graphics_system_->presenter()->SetGuestOutputsPerFrame(enabled ? 2 : 1);
    interp_presenter_doubled_ = enabled;
  }
  if (!enabled) {
    if (interp_recording_) {
      interp_recording_ = false;
      interp_frames_[0].Clear();
      interp_frames_[1].Clear();
    }
    return false;
  }
  interp_skip_record_ = true;  // the swap packet itself isn't part of the frame
  InterpFrame& cur = interp_frames_[interp_current_];
  InterpFrame& prev = interp_frames_[interp_current_ ^ 1];
  bool presented = false;
  if (interp_recording_ && cur.started) {
    cur.stream.push_back(0);  // pad (InterpReplay)
    const bool exact = REXCVAR_GET(frame_interpolation_exact);
    uint32_t jumped = 0;
    const float match =
        InterpBuildTable(prev, cur, exact ? 1.0f : 0.5f, interp_table_blend_, &jumped);
    const uint32_t draws = uint32_t(cur.draw_key.size());
    const bool cut = draws && jumped * 100 > uint32_t(REXCVAR_GET(frame_interpolation_max_cut)) *
                                                 std::max<uint32_t>(1, uint32_t(match * draws));
    const bool use = match * 100.0f >= float(REXCVAR_GET(frame_interpolation_min_match)) && !cut;
    if (use) {
      // The register file at the frame's end: the guest's next packets continue from it.
      interp_regs_end_.assign(register_file_->values,
                              register_file_->values + RegisterFile::kRegisterCount);
      const uint64_t bin_mask_end = bin_mask_, bin_select_end = bin_select_;
      Shader* const vs_end = active_vertex_shader_;
      Shader* const ps_end = active_pixel_shader_;
      const auto t0 = std::chrono::steady_clock::now();
      const bool defer_present =
          REXCVAR_GET(frame_interpolation_deferred_present) && SupportsDeferredPresent();
      ui::Presenter* const presenter =
          graphics_system_ ? graphics_system_->presenter() : nullptr;
      const bool capture_exact = REXCVAR_GET(frame_interpolation_capture_exact) && defer_present &&
                                 presenter && presenter->CanHoldGuestOutput();
      auto t1 = t0, t2 = t0, t3 = t0;
      if (capture_exact) {
        // The guest's own draws have just left the exact frame in the render targets and the
        // frontbuffer: capture it into the presenter's held output before the in-between replay
        // draws over it. Then replay only the in-between frame and present it; the presenter paints
        // the captured exact frame at its due time, half a guest frame after the in-between present.
        interp_hold_output_ = true;
        IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
        interp_hold_output_ = false;
        InterpReplay(cur, &interp_table_blend_);
        IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
        t1 = std::chrono::steady_clock::now();
        const double guest_ms =
            1000.0 / std::clamp(REXCVAR_GET(video_mode_refresh_rate), 24.0, 240.0);
        const double frames =
            std::clamp(std::round(interp_last_delta_ms_ / guest_ms), 1.0, 4.0);
        const auto half = std::chrono::microseconds(int64_t(0.5 * frames * guest_ms * 1000.0));
        presenter->ScheduleHeldGuestOutput(t1 + half);
        t2 = t1;
        t3 = t1;
      } else {
        InterpReplay(cur, &interp_table_blend_);
        IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
        t1 = std::chrono::steady_clock::now();
        // The frame itself, half a guest frame after the in-between one.
        InterpReplay(cur, &cur.write_value);
        t2 = std::chrono::steady_clock::now();
        // When the exact frame is presented (frame_interpolation_even_presents / deferred present:
        // half a guest frame after the in-between present; otherwise half a guest frame after the
        // guest's swap arrived, so the CP thread is held at most that long).
        auto deadline = std::max(
            t2, now + std::chrono::microseconds(
                          int64_t(std::clamp(interp_interval_ms_ * 0.5, 2.0, 12.0) * 1000.0)));
        if (REXCVAR_GET(frame_interpolation_even_presents) || defer_present) {
          // Half a guest frame after the in-between present itself, in whole guest frames of the
          // video mode's rate: the two presents are evenly spaced, and a late guest frame cannot
          // stretch the wait (a measured interval of 22 ms on a 60 Hz game is one guest frame, not
          // 11 ms + 11 ms).
          const double guest_ms =
              1000.0 / std::clamp(REXCVAR_GET(video_mode_refresh_rate), 24.0, 240.0);
          const double frames =
              std::clamp(std::round(interp_last_delta_ms_ / guest_ms), 1.0, 4.0);
          const auto half = std::chrono::microseconds(int64_t(0.5 * frames * guest_ms * 1000.0));
          deadline = std::max(t2, t1 + half);
        }
        if (defer_present) {
          // The presenter paints the exact frame when it is due (Presenter::PresentDelayThread):
          // the command processor thread does not wait, so the guest's next frame is not held back
          // by the wait for the second present.
          interp_present_not_before_ = deadline;
          IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
          interp_present_not_before_ = {};
        } else {
          std::this_thread::sleep_until(deadline - std::chrono::microseconds(1000));
          while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
          }
          IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
        }
        t3 = std::chrono::steady_clock::now();
      }
      std::memcpy(register_file_->values, interp_regs_end_.data(),
                  sizeof(uint32_t) * RegisterFile::kRegisterCount);
      bin_mask_ = bin_mask_end;
      bin_select_ = bin_select_end;
      active_vertex_shader_ = vs_end;
      active_pixel_shader_ = ps_end;
      OnRegisterFileRestored();
      presented = true;
      if (int32_t n = REXCVAR_GET(frame_interpolation_log); n > 0) {
        REXCVAR_SET(frame_interpolation_log, n - 1);
        if (capture_exact) {
          REXGPU_INFO(
              "[interp] frame {}: {} draws, {:.0f}% matched, {} jumped, {} constant writes, {} "
              "packet dwords; exact captured, in-between replay+present {:.2f} ms, exact present "
              "scheduled +{:.2f} ms (interval {:.2f} ms)",
              counter_, draws, match * 100.0f, jumped, cur.write_value.size(), cur.stream.size(),
              std::chrono::duration<double, std::milli>(t1 - t0).count(),
              std::chrono::duration<double, std::milli>(t3 - t1).count(), interp_interval_ms_);
        } else {
          REXGPU_INFO(
              "[interp] frame {}: {} draws, {:.0f}% matched, {} jumped, {} constant writes, {} "
              "packet dwords; replay+present {:.2f} ms, exact replay {:.2f} ms, second present at "
              "+{:.2f} ms (interval {:.2f} ms)",
              counter_, draws, match * 100.0f, jumped, cur.write_value.size(), cur.stream.size(),
              std::chrono::duration<double, std::milli>(t1 - t0).count(),
              std::chrono::duration<double, std::milli>(t2 - t1).count(),
              std::chrono::duration<double, std::milli>(t3 - t1).count(), interp_interval_ms_);
        }
      }
    } else if (int32_t n = REXCVAR_GET(frame_interpolation_log); n > 0) {
      REXCVAR_SET(frame_interpolation_log, n - 1);
      REXGPU_INFO("[interp] frame {}: shown once ({} draws, {:.0f}% matched, {} jumped{})", counter_,
                  draws, match * 100.0f, jumped, cut ? ", a cut" : "");
    }
  }
  if (!presented) {
    IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
  }
  // The next frame records into the other slot; this one becomes the previous.
  interp_current_ ^= 1;
  InterpBeginFrame(interp_frames_[interp_current_]);
  interp_recording_ = true;
  return true;
}

}  // namespace rex::graphics

