/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <chrono>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include <rex/graphics/util/bit_scan.h>
#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/bit.h>
#include <rex/dbg.h>
#include <rex/graphics/shared_memory.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>
#include <cstdlib>
#include <string>

REXCVAR_DEFINE_STRING(debug_log_shared_memory_range, "", "GPU/Debug",
                      "Log GPU uploads and CPU write invalidations of guest memory overlapping "
                      "this physical range, as \"start-end\" in hex");

REXCVAR_DEFINE_BOOL(gpu_resolve_yields_to_newer_cpu_writes, true, "GPU",
                    "A resolve the GPU thread executes after the CPU already wrote the same pages (the CPU "
                    "having moved on, e.g. freeing a render target and loading textures there) does not "
                    "overwrite the CPU's data, as on the console, where the resolve finishes first. Off: the "
                    "late resolve wins (GRAW HUD frame garbage).")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(debug_log_gpu_written_ranges, false, "GPU/Debug",
                    "Log each distinct memory range the GPU writes (resolves, memexport) once");

namespace rex::graphics {

namespace {
bool DebugSharedMemoryRangeHit(uint32_t start, uint32_t length) {
  static std::string range_text;
  static uint32_t range_start = 0, range_end = 0;
  const std::string& cvar_text = REXCVAR_GET(debug_log_shared_memory_range);
  if (cvar_text.empty()) {
    return false;
  }
  if (cvar_text != range_text) {
    range_text = cvar_text;
    range_start = range_end = 0;
    size_t dash = range_text.find('-');
    if (dash != std::string::npos) {
      range_start = uint32_t(std::strtoul(range_text.substr(0, dash).c_str(), nullptr, 16));
      range_end = uint32_t(std::strtoul(range_text.substr(dash + 1).c_str(), nullptr, 16));
    }
  }
  return range_end > range_start && start < range_end && range_start < start + length;
}
std::atomic<uint64_t> cpu_write_epoch{1};
std::atomic<uint64_t> current_submission_cpu_epoch{UINT64_MAX};
}  // namespace

static SharedMemory* debug_shared_memory_instance = nullptr;
static uint32_t DebugMs() {
  static const auto start = std::chrono::steady_clock::now();
  return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
}

uint64_t CpuWriteEpoch() {
  return cpu_write_epoch.load(std::memory_order_acquire);
}
uint64_t CurrentSubmissionCpuEpoch() {
  return current_submission_cpu_epoch.load(std::memory_order_acquire);
}
void SetCurrentSubmissionCpuEpoch(uint64_t epoch) {
  current_submission_cpu_epoch.store(epoch, std::memory_order_release);
}

SharedMemory::SharedMemory(memory::Memory& memory) : memory_(memory) {
  page_size_log2_ = rex::log2_ceil(uint32_t(rex::memory::page_size()));
}

SharedMemory::~SharedMemory() {
  ShutdownCommon();
}

void SharedMemory::InitializeCommon() {
  num_system_page_flags_ = ((kBufferSize >> page_size_log2_) + 63) / 64;
  system_page_flags_valid_.assign(num_system_page_flags_, 0);
  system_page_flags_valid_and_gpu_written_.assign(num_system_page_flags_, 0);
  page_cpu_write_epoch_.assign(kBufferSize >> page_size_log2_, 0);
  if (REXCVAR_GET(debug_log_gpu_written_ranges)) {
    const size_t pages = kBufferSize >> page_size_log2_;
    debug_last_gpu_write_start_.assign(pages, 0);
    debug_last_gpu_write_length_.assign(pages, 0);
    debug_last_gpu_write_ms_.assign(pages, 0);
    debug_last_cpu_write_ms_.assign(pages, 0);
  }
  debug_shared_memory_instance = this;

  memory_invalidation_callback_handle_ =
      memory_.RegisterPhysicalMemoryInvalidationCallback(MemoryInvalidationCallbackThunk, this);
}

void SharedMemory::InitializeSparseHostGpuMemory(uint32_t granularity_log2) {
  assert_true(granularity_log2 <= kBufferSizeLog2);
  assert_true(host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX);
  host_gpu_memory_sparse_granularity_log2_ = granularity_log2;
  host_gpu_memory_sparse_allocated_.resize(
      size_t(1) << (std::max(kBufferSizeLog2 - granularity_log2, uint32_t(6)) - 6));
}

void SharedMemory::ShutdownCommon() {
  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, false);
  assert_true(global_watches_.empty());
  // No watches now, so no references to the pools accessible by guest threads -
  // safe not to enter the global critical region.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  for (WatchNode* pool : watch_node_pools_) {
    delete[] pool;
  }
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  for (WatchRange* pool : watch_range_pools_) {
    delete[] pool;
  }
  watch_range_pools_.clear();

  if (memory_invalidation_callback_handle_ != nullptr) {
    memory_.UnregisterPhysicalMemoryInvalidationCallback(memory_invalidation_callback_handle_);
    memory_invalidation_callback_handle_ = nullptr;
  }

  if (host_gpu_memory_sparse_used_bytes_) {
    host_gpu_memory_sparse_used_bytes_ = 0;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_used_mb", 0);
  }
  if (host_gpu_memory_sparse_allocations_) {
    host_gpu_memory_sparse_allocations_ = 0;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_allocations", 0);
  }
  host_gpu_memory_sparse_allocated_.clear();
  host_gpu_memory_sparse_allocated_.shrink_to_fit();
  host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;

  system_page_flags_valid_.clear();
  system_page_flags_valid_.shrink_to_fit();
  system_page_flags_valid_and_gpu_written_.clear();
  system_page_flags_valid_and_gpu_written_.shrink_to_fit();
  num_system_page_flags_ = 0;
}

void SharedMemory::InvalidateAllPages() {
  auto global_lock = global_critical_region_.Acquire();

  std::fill(system_page_flags_valid_.begin(), system_page_flags_valid_.end(), uint64_t(0));
  std::fill(system_page_flags_valid_and_gpu_written_.begin(),
            system_page_flags_valid_and_gpu_written_.end(), uint64_t(0));
}

void SharedMemory::SetSystemPageBlocksValidWithGpuDataWritten() {
  auto global_lock = global_critical_region_.Acquire();

  // Pages that are valid only because the CPU uploaded them lose their valid
  // bit here, so the next frame re-reads them from guest memory.
  system_page_flags_valid_ = system_page_flags_valid_and_gpu_written_;
}

void SharedMemory::DebugCopyPageFlags(std::vector<uint64_t>& valid,
                                      std::vector<uint64_t>& valid_and_gpu_written) {
  auto global_lock = global_critical_region_.Acquire();
  valid = system_page_flags_valid_;
  valid_and_gpu_written = system_page_flags_valid_and_gpu_written_;
}

void SharedMemory::ClearCache() {
  // Keeping GPU-written data, so "invalidated by GPU".
  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, true);
  // No watches now, so no references to the pools accessible by guest threads -
  // safe not to enter the global critical region.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  for (WatchNode* pool : watch_node_pools_) {
    delete[] pool;
  }
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  for (WatchRange* pool : watch_range_pools_) {
    delete[] pool;
  }
  watch_range_pools_.clear();
  SetSystemPageBlocksValidWithGpuDataWritten();
}

SharedMemory::GlobalWatchHandle SharedMemory::RegisterGlobalWatch(GlobalWatchCallback callback,
                                                                  void* callback_context) {
  GlobalWatch* watch = new GlobalWatch;
  watch->callback = callback;
  watch->callback_context = callback_context;

  auto global_lock = global_critical_region_.Acquire();
  global_watches_.push_back(watch);

  return reinterpret_cast<GlobalWatchHandle>(watch);
}

void SharedMemory::UnregisterGlobalWatch(GlobalWatchHandle handle) {
  auto watch = reinterpret_cast<GlobalWatch*>(handle);

  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = std::find(global_watches_.begin(), global_watches_.end(), watch);
    assert_false(it == global_watches_.end());
    if (it != global_watches_.end()) {
      global_watches_.erase(it);
    }
  }

  delete watch;
}

SharedMemory::WatchHandle SharedMemory::WatchMemoryRange(uint32_t start, uint32_t length,
                                                         WatchCallback callback,
                                                         void* callback_context,
                                                         void* callback_data,
                                                         uint64_t callback_argument) {
  if (length == 0 || start >= kBufferSize) {
    return nullptr;
  }
  length = std::min(length, kBufferSize - start);
  uint32_t watch_page_first = start >> page_size_log2_;
  uint32_t watch_page_last = (start + length - 1) >> page_size_log2_;
  uint32_t bucket_first = watch_page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  uint32_t bucket_last = watch_page_last << page_size_log2_ >> kWatchBucketSizeLog2;

  auto global_lock = global_critical_region_.Acquire();

  // Allocate the range.
  WatchRange* range = watch_range_first_free_;
  if (range != nullptr) {
    watch_range_first_free_ = range->next_free;
  } else {
    if (watch_range_pools_.empty() || watch_range_current_pool_allocated_ >= kWatchRangePoolSize) {
      watch_range_pools_.push_back(new WatchRange[kWatchRangePoolSize]);
      watch_range_current_pool_allocated_ = 0;
    }
    range = &(watch_range_pools_.back()[watch_range_current_pool_allocated_++]);
  }
  range->callback = callback;
  range->callback_context = callback_context;
  range->callback_data = callback_data;
  range->callback_argument = callback_argument;
  range->page_first = watch_page_first;
  range->page_last = watch_page_last;

  // Allocate and link the nodes.
  WatchNode* node_previous = nullptr;
  for (uint32_t i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_node_first_free_;
    if (node != nullptr) {
      watch_node_first_free_ = node->next_free;
    } else {
      if (watch_node_pools_.empty() || watch_node_current_pool_allocated_ >= kWatchNodePoolSize) {
        watch_node_pools_.push_back(new WatchNode[kWatchNodePoolSize]);
        watch_node_current_pool_allocated_ = 0;
      }
      node = &(watch_node_pools_.back()[watch_node_current_pool_allocated_++]);
    }
    node->range = range;
    node->range_node_next = nullptr;
    if (node_previous != nullptr) {
      node_previous->range_node_next = node;
    } else {
      range->node_first = node;
    }
    node_previous = node;
    node->bucket_node_previous = nullptr;
    node->bucket_node_next = watch_buckets_[i];
    if (watch_buckets_[i] != nullptr) {
      watch_buckets_[i]->bucket_node_previous = node;
    }
    watch_buckets_[i] = node;
  }

  return reinterpret_cast<WatchHandle>(range);
}

void SharedMemory::UnwatchMemoryRange(WatchHandle handle) {
  auto global_lock = global_critical_region_.Acquire();
  UnlinkWatchRange(reinterpret_cast<WatchRange*>(handle));
}

void SharedMemory::FireWatches(uint32_t page_first, uint32_t page_last, bool invalidated_by_gpu) {
  uint32_t address_first = page_first << page_size_log2_;
  uint32_t address_last = (page_last << page_size_log2_) + ((1 << page_size_log2_) - 1);
  uint32_t bucket_first = address_first >> kWatchBucketSizeLog2;
  uint32_t bucket_last = address_last >> kWatchBucketSizeLog2;

  auto global_lock = global_critical_region_.Acquire();

  // Fire global watches.
  for (const auto global_watch : global_watches_) {
    global_watch->callback(global_lock, global_watch->callback_context, address_first, address_last,
                           invalidated_by_gpu);
  }

  // Fire per-range watches.
  for (uint32_t i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_buckets_[i];
    while (node != nullptr) {
      WatchRange* range = node->range;
      // Store the next node now since when the callback is triggered, the links
      // will be broken.
      node = node->bucket_node_next;
      if (page_first <= range->page_last && page_last >= range->page_first) {
        range->callback(global_lock, range->callback_context, range->callback_data,
                        range->callback_argument, invalidated_by_gpu);
        UnlinkWatchRange(range);
      }
    }
  }
}

void SharedMemory::RangeWrittenByGpu(uint32_t start, uint32_t length) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  if (REXCVAR_GET(debug_log_gpu_written_ranges)) {
    // Each distinct range once: which memory resolves and memexport claim (stale-texture hunts).
    // Logged again when a range is written after a pause of 1 s or more (a new scene using it).
    static std::mutex logged_mutex;
    static std::map<uint64_t, std::pair<uint64_t, uint32_t>> logged;  // range -> (last ms, writes)
    std::lock_guard<std::mutex> lock(logged_mutex);
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());
    // Pages of the range no longer valid: the CPU wrote or freed them since the GPU last wrote there.
    uint32_t invalid_pages = 0;
    {
      auto global_lock = global_critical_region_.Acquire();
      for (uint32_t page = start >> page_size_log2_; page <= (start + length - 1) >> page_size_log2_;
           ++page) {
        if (!(system_page_flags_valid_[page >> 6] & (uint64_t(1) << (page & 63)))) {
          ++invalid_pages;
        }
      }
    }
    auto [it, inserted] = logged.try_emplace((uint64_t(start) << 32) | length, now, 0);
    ++it->second.second;
    if (!inserted && invalid_pages) {
      REXGPU_INFO("[gpu over cpu-written] {:08X}+{:X}: {} pages the CPU changed since the last GPU write "
                  "({} ms ago)", start, length, invalid_pages, now - it->second.first);
    }
    if (inserted || now - it->second.first >= 1000) {
      REXGPU_INFO("[gpu written] {:08X}+{:X}{}", start, length,
                  inserted ? "" : fmt::format(" again after {} ms (write {})", now - it->second.first,
                                              it->second.second));
    }
    it->second.first = now;
  }
  if (!debug_last_gpu_write_ms_.empty()) {
    auto global_lock = global_critical_region_.Acquire();
    const uint32_t ms = DebugMs();
    for (uint32_t page = start >> page_size_log2_; page <= (start + length - 1) >> page_size_log2_; ++page) {
      debug_last_gpu_write_start_[page] = start;
      debug_last_gpu_write_length_[page] = length;
      debug_last_gpu_write_ms_[page] = ms;
    }
  }
  RangeWrittenByGpu(start, length, CurrentSubmissionCpuEpoch());
}

void SharedMemory::RangeWrittenByGpu(uint32_t start, uint32_t length, uint64_t submission_cpu_epoch) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  uint32_t page_first = start >> page_size_log2_;
  uint32_t page_last = (start + length - 1) >> page_size_log2_;
  // The whole-memory fallback for memexport with unknown destinations keeps the plain rule (a page walk
  // over all of memory per draw would cost too much).
  if (!REXCVAR_GET(gpu_resolve_yields_to_newer_cpu_writes) || submission_cpu_epoch == UINT64_MAX ||
      length > (uint32_t(64) << 20)) {
    // Trigger modification callbacks so, for instance, resolved data is loaded to the texture.
    FireWatches(page_first, page_last, true);
    // Mark the range as valid (so pages are not reuploaded until modified by the CPU) and watch it so
    // the CPU can reuse it and this will be caught.
    MakeRangeValid(start, length, true);
    return;
  }
  // Runs of pages the CPU didn't write after the submission: those take the GPU's data.
  std::vector<std::pair<uint32_t, uint32_t>> gpu_runs;
  uint32_t kept = 0;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t page = page_first; page <= page_last; ++page) {
      if (page_cpu_write_epoch_[page] > submission_cpu_epoch) {
        ++kept;
        continue;
      }
      if (!gpu_runs.empty() && gpu_runs.back().second + 1 == page) {
        gpu_runs.back().second = page;
      } else {
        gpu_runs.emplace_back(page, page);
      }
    }
  }
  if (!debug_last_gpu_write_ms_.empty() && length >= 0x100000) {
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t page = page_first; page <= page_last; ++page) {
      lo = std::min(lo, page_cpu_write_epoch_[page]);
      hi = std::max(hi, page_cpu_write_epoch_[page]);
    }
    REXGPU_INFO("[gpu write] {:08X}+{:X} at {} ms: submission epoch {}, now {}, page epochs {}..{}, kept {}",
                start, length, DebugMs(), submission_cpu_epoch, CpuWriteEpoch(), lo, hi, kept);
  }
  if (!kept) {
    FireWatches(page_first, page_last, true);
    MakeRangeValid(start, length, true);
    return;
  }
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1) < 16) {
    REXGPU_INFO("Late resolve to {:08X}+{:X}: {} of {} pages were written by the CPU after the resolve "
                "was submitted and keep the CPU's data", start, length, kept, page_last - page_first + 1);
  }
  FireWatches(page_first, page_last, true);
  {
    // The GPU's copy of the kept pages now holds the resolve's data (the resolve wrote the buffer anyway,
    // and RequestRange may have just marked them valid): mark them out of date so they are uploaded again
    // from guest memory, which holds the CPU's newer data.
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t page = page_first; page <= page_last; ++page) {
      if (page_cpu_write_epoch_[page] > submission_cpu_epoch) {
        const uint64_t bit = uint64_t(1) << (page & 63);
        system_page_flags_valid_[page >> 6] &= ~bit;
        system_page_flags_valid_and_gpu_written_[page >> 6] &= ~bit;
      }
    }
  }
  for (const auto& run : gpu_runs) {
    MakeRangeValid(run.first << page_size_log2_, (run.second - run.first + 1) << page_size_log2_, true);
  }
}

void SharedMemory::DebugLogPageFlags(uint32_t start, uint32_t length) {
  if (!length || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  auto global_lock = global_critical_region_.Acquire();
  const bool have_history = !debug_last_gpu_write_ms_.empty();
  uint32_t run_first = UINT32_MAX;
  std::string run_desc;
  auto describe = [&](uint32_t page) {
    const uint64_t bit = uint64_t(1) << (page & 63);
    const bool valid = system_page_flags_valid_[page >> 6] & bit;
    const bool gpu = system_page_flags_valid_and_gpu_written_[page >> 6] & bit;
    std::string d = valid ? (gpu ? "valid, GPU-written" : "valid") : "invalid";
    if (have_history) {
      if (debug_last_gpu_write_ms_[page]) {
        d += fmt::format("; last GPU write {:08X}+{:X} at {} ms", debug_last_gpu_write_start_[page],
                         debug_last_gpu_write_length_[page], debug_last_gpu_write_ms_[page]);
      }
      if (debug_last_cpu_write_ms_[page]) {
        d += fmt::format("; last CPU change seen at {} ms", debug_last_cpu_write_ms_[page]);
      }
    }
    return d;
  };
  const uint32_t page_first = start >> page_size_log2_, page_last = (start + length - 1) >> page_size_log2_;
  for (uint32_t page = page_first; page <= page_last + 1; ++page) {
    std::string d = page <= page_last ? describe(page) : std::string();
    if (page > page_last || d != run_desc) {
      if (run_first != UINT32_MAX) {
        REXGPU_INFO("[page flags] {:08X}+{:X}: {} (now {} ms)", run_first << page_size_log2_,
                    (page - run_first) << page_size_log2_, run_desc, DebugMs());
      }
      run_first = page;
      run_desc = std::move(d);
    }
  }
}

void DebugPageFlagsCommandEntry(std::string_view args);
namespace {
void DebugPageFlagsCommand(std::string_view args) {
  // <hex address>,<hex length>[;<hex address>,<hex length>...]
  while (!args.empty()) {
    const size_t end = std::min(args.find(';'), args.size());
    std::string_view one = args.substr(0, end);
    args = end < args.size() ? args.substr(end + 1) : std::string_view();
    const size_t comma = one.find(',');
    if (comma == std::string_view::npos || !debug_shared_memory_instance) {
      continue;
    }
    debug_shared_memory_instance->DebugLogPageFlags(
        uint32_t(std::stoul(std::string(one.substr(0, comma)), nullptr, 16)),
        uint32_t(std::stoul(std::string(one.substr(comma + 1)), nullptr, 16)));
  }
}
}  // namespace
void DebugPageFlagsCommandEntry(std::string_view args) {
  DebugPageFlagsCommand(args);
}

bool SharedMemory::AllocateSparseHostGpuMemoryRange(uint32_t offset_allocations,
                                                    uint32_t length_allocations) {
  assert_always(
      "Sparse host GPU memory allocation has been initialized, but the "
      "implementation doesn't provide AllocateSparseHostGpuMemoryRange");
  return false;
}

void SharedMemory::MakeRangeValid(uint32_t start, uint32_t length, bool written_by_gpu) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  if (DebugSharedMemoryRangeHit(start, length)) {
    REXGPU_WARN("shared memory range: made valid {:08X}+{:X} by_gpu {}", start, length,
                written_by_gpu);
  }
  length = std::min(length, kBufferSize - start);
  uint32_t last = start + length - 1;
  uint32_t valid_page_first = start >> page_size_log2_;
  uint32_t valid_page_last = last >> page_size_log2_;
  uint32_t valid_block_first = valid_page_first >> 6;
  uint32_t valid_block_last = valid_page_last >> 6;

  {
    auto global_lock = global_critical_region_.Acquire();

    for (uint32_t i = valid_block_first; i <= valid_block_last; ++i) {
      uint64_t valid_bits = UINT64_MAX;
      if (i == valid_block_first) {
        valid_bits &= ~((uint64_t(1) << (valid_page_first & 63)) - 1);
      }
      if (i == valid_block_last && (valid_page_last & 63) != 63) {
        valid_bits &= (uint64_t(1) << ((valid_page_last & 63) + 1)) - 1;
      }
      system_page_flags_valid_[i] |= valid_bits;
      uint64_t& gpu_written = system_page_flags_valid_and_gpu_written_[i];
      gpu_written = written_by_gpu ? (gpu_written | valid_bits) : (gpu_written & ~valid_bits);
    }
  }

  if (memory_invalidation_callback_handle_) {
    memory().EnablePhysicalMemoryAccessCallbacks(
        valid_page_first << page_size_log2_,
        (valid_page_last - valid_page_first + 1) << page_size_log2_, true, false);
  }
}

void SharedMemory::UnlinkWatchRange(WatchRange* range) {
  uint32_t bucket = range->page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  WatchNode* node = range->node_first;
  while (node != nullptr) {
    WatchNode* node_next = node->range_node_next;
    if (node->bucket_node_previous != nullptr) {
      node->bucket_node_previous->bucket_node_next = node->bucket_node_next;
    } else {
      watch_buckets_[bucket] = node->bucket_node_next;
    }
    if (node->bucket_node_next != nullptr) {
      node->bucket_node_next->bucket_node_previous = node->bucket_node_previous;
    }
    node->next_free = watch_node_first_free_;
    watch_node_first_free_ = node;
    node = node_next;
    ++bucket;
  }
  range->next_free = watch_range_first_free_;
  watch_range_first_free_ = range;
}

bool SharedMemory::RequestRanges(const std::pair<uint32_t, uint32_t>* ranges, size_t count) {
  if (ranges == nullptr || !count) {
    return true;
  }
  if (count == 1) {
    return RequestRange(ranges[0].first, ranges[0].second);
  }

  // Some texture or buffer is empty, for example - safe to draw in this case.
  std::vector<std::pair<uint32_t, uint32_t>> merged_ranges;
  merged_ranges.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    uint32_t start = ranges[i].first;
    uint32_t length = ranges[i].second;
    if (!length) {
      continue;
    }
    if (start > kBufferSize || (kBufferSize - start) < length) {
      return false;
    }
    merged_ranges.emplace_back(start, length);
  }
  if (merged_ranges.empty()) {
    return true;
  }

  SCOPE_profile_cpu_f("gpu");

  std::sort(merged_ranges.begin(), merged_ranges.end(),
            [](const std::pair<uint32_t, uint32_t>& a, const std::pair<uint32_t, uint32_t>& b) {
              return a.first < b.first;
            });
  size_t merged_write = 0;
  for (size_t i = 1; i < merged_ranges.size(); ++i) {
    std::pair<uint32_t, uint32_t>& range_previous = merged_ranges[merged_write];
    const std::pair<uint32_t, uint32_t>& range_current = merged_ranges[i];
    uint64_t previous_end = uint64_t(range_previous.first) + uint64_t(range_previous.second);
    uint64_t current_start = uint64_t(range_current.first);
    if (current_start <= previous_end) {
      uint64_t current_end = current_start + uint64_t(range_current.second);
      if (current_end > previous_end) {
        range_previous.second = uint32_t(current_end - uint64_t(range_previous.first));
      }
    } else {
      merged_ranges[++merged_write] = range_current;
    }
  }
  merged_ranges.resize(merged_write + 1);

  for (const std::pair<uint32_t, uint32_t>& range : merged_ranges) {
    if (!EnsureHostGpuMemoryAllocated(range.first, range.second)) {
      return false;
    }
  }

  upload_ranges_.clear();
  auto append_upload_range = [this](uint32_t page_start, uint32_t page_count) {
    if (!page_count) {
      return;
    }
    if (!upload_ranges_.empty()) {
      std::pair<uint32_t, uint32_t>& last_upload_range = upload_ranges_.back();
      if (last_upload_range.first + last_upload_range.second == page_start) {
        last_upload_range.second += page_count;
        return;
      }
    }
    upload_ranges_.emplace_back(page_start, page_count);
  };
  {
    auto global_lock = global_critical_region_.Acquire();
    for (const std::pair<uint32_t, uint32_t>& range : merged_ranges) {
      uint32_t page_first = range.first >> page_size_log2_;
      uint32_t page_last = (range.first + range.second - 1) >> page_size_log2_;
      uint32_t block_first = page_first >> 6;
      uint32_t block_last = page_last >> 6;
      uint32_t range_start = UINT32_MAX;
      for (uint32_t i = block_first; i <= block_last; ++i) {
        uint64_t block_valid = system_page_flags_valid_[i];
        // Consider pages in the block outside the requested range valid.
        if (i == block_first) {
          uint64_t block_before = (uint64_t(1) << (page_first & 63)) - 1;
          block_valid |= block_before;
        }
        if (i == block_last && (page_last & 63) != 63) {
          uint64_t block_inside = (uint64_t(1) << ((page_last & 63) + 1)) - 1;
          block_valid |= ~block_inside;
        }

        while (true) {
          uint32_t block_page;
          if (range_start == UINT32_MAX) {
            // Check if need to open a new range.
            if (!rex::graphics::ScanLowestBit(~block_valid, &block_page)) {
              break;
            }
            range_start = (i << 6) + block_page;
          } else {
            // Check if need to close the range.
            // Ignore the valid pages before the beginning of the range.
            uint64_t block_valid_from_start = block_valid;
            if (i == (range_start >> 6)) {
              block_valid_from_start &= ~((uint64_t(1) << (range_start & 63)) - 1);
            }
            if (!rex::graphics::ScanLowestBit(block_valid_from_start, &block_page)) {
              break;
            }
            append_upload_range(range_start, (i << 6) + block_page - range_start);
            // In the next iteration within this block, consider this range
            // valid since it has been queued for upload.
            block_valid |= (uint64_t(1) << block_page) - 1;
            range_start = UINT32_MAX;
          }
        }
      }
      if (range_start != UINT32_MAX) {
        append_upload_range(range_start, page_last + 1 - range_start);
      }
    }
  }

  COUNT_profile_set("gpu/shared_memory/request_ranges_count", uint32_t(count));
  COUNT_profile_set("gpu/shared_memory/request_ranges_merged_count",
                    uint32_t(merged_ranges.size()));
  COUNT_profile_set("gpu/shared_memory/request_ranges_upload_count",
                    uint32_t(upload_ranges_.size()));

  if (upload_ranges_.empty()) {
    return true;
  }

  return UploadRanges(upload_ranges_);
}

bool SharedMemory::RequestRange(uint32_t start, uint32_t length) {
  // Some texture or buffer is empty, for example - safe to draw in this case.
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }

  SCOPE_profile_cpu_f("gpu");

  if (!EnsureHostGpuMemoryAllocated(start, length)) {
    return false;
  }

  const uint32_t page_first = start >> page_size_log2_;
  const uint32_t page_last = (start + length - 1) >> page_size_log2_;
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;

  upload_ranges_.clear();
  auto append_upload_range = [this](uint32_t page_start, uint32_t page_count) {
    if (!page_count) {
      return;
    }
    if (!upload_ranges_.empty()) {
      std::pair<uint32_t, uint32_t>& last_upload_range = upload_ranges_.back();
      if (last_upload_range.first + last_upload_range.second == page_start) {
        last_upload_range.second += page_count;
        return;
      }
    }
    upload_ranges_.emplace_back(page_start, page_count);
  };
  {
    auto global_lock = global_critical_region_.Acquire();
    const uint64_t* valid_flags = system_page_flags_valid_.data();
    uint32_t range_start = UINT32_MAX;
    for (uint32_t i = block_first; i <= block_last; ++i) {
      uint64_t block_valid = valid_flags ? valid_flags[i] : 0;
      // Consider pages in the block outside the requested range valid.
      if (i == block_first) {
        uint64_t block_before = (uint64_t(1) << (page_first & 63)) - 1;
        block_valid |= block_before;
      }
      if (i == block_last && (page_last & 63) != 63) {
        uint64_t block_inside = (uint64_t(1) << ((page_last & 63) + 1)) - 1;
        block_valid |= ~block_inside;
      }

      while (true) {
        uint32_t block_page;
        if (range_start == UINT32_MAX) {
          if (!rex::graphics::ScanLowestBit(~block_valid, &block_page)) {
            break;
          }
          range_start = (i << 6) + block_page;
        } else {
          uint64_t block_valid_from_start = block_valid;
          if (i == (range_start >> 6)) {
            block_valid_from_start &= ~((uint64_t(1) << (range_start & 63)) - 1);
          }
          if (!rex::graphics::ScanLowestBit(block_valid_from_start, &block_page)) {
            break;
          }
          append_upload_range(range_start, (i << 6) + block_page - range_start);
          block_valid |= (uint64_t(1) << block_page) - 1;
          range_start = UINT32_MAX;
        }
      }
    }
    if (range_start != UINT32_MAX) {
      append_upload_range(range_start, page_last + 1 - range_start);
    }
  }

  COUNT_profile_set("gpu/shared_memory/request_ranges_count", 1);
  COUNT_profile_set("gpu/shared_memory/request_ranges_merged_count", 1);
  COUNT_profile_set("gpu/shared_memory/request_ranges_upload_count",
                    uint32_t(upload_ranges_.size()));

  if (upload_ranges_.empty()) {
    return true;
  }

  return UploadRanges(upload_ranges_);
}

std::pair<uint32_t, uint32_t> SharedMemory::MemoryInvalidationCallbackThunk(
    void* context_ptr, uint32_t physical_address_start, uint32_t length, bool exact_range) {
  return reinterpret_cast<SharedMemory*>(context_ptr)
      ->MemoryInvalidationCallback(physical_address_start, length, exact_range);
}

std::pair<uint32_t, uint32_t> SharedMemory::MemoryInvalidationCallback(
    uint32_t physical_address_start, uint32_t length, bool exact_range) {
  if (length == 0 || physical_address_start >= kBufferSize) {
    return std::make_pair(uint32_t(0), UINT32_MAX);
  }
  length = std::min(length, kBufferSize - physical_address_start);
  if (DebugSharedMemoryRangeHit(physical_address_start, length)) {
    const auto& d = rex::memory::GetPhysicalMemoryInvalidationDiagnostics();
    REXGPU_WARN(
        "shared memory range: CPU invalidation {:08X}+{:X} exact {} (thread {:X} lr {:08X} "
        "virtual {:08X})",
        physical_address_start, length, exact_range, d.valid ? d.thread_id : 0xFFFFFFFFu,
        d.valid ? d.lr : 0u, d.valid ? d.virtual_address : 0u);
  }
  uint32_t physical_address_last = physical_address_start + (length - 1);

  uint32_t page_first = physical_address_start >> page_size_log2_;
  uint32_t page_last = physical_address_last >> page_size_log2_;
  uint32_t block_first = page_first >> 6;
  uint32_t block_last = page_last >> 6;

  auto global_lock = global_critical_region_.Acquire();

  {
    // Stamp the pages the CPU really wrote (not the widened range below).
    const uint64_t epoch = cpu_write_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (uint32_t page = page_first; page <= page_last; ++page) {
      page_cpu_write_epoch_[page] = epoch;
    }
    if (!debug_last_cpu_write_ms_.empty()) {
      const uint32_t ms = DebugMs();
      for (uint32_t page = page_first; page <= page_last; ++page) {
        debug_last_cpu_write_ms_[page] = ms;
      }
    }
  }

  if (!exact_range) {
    // Check if a somewhat wider range (up to 256 KB with 4 KB pages) can be
    // invalidated - if no GPU-written data nearby that was not intended to be
    // invalidated since it's not in sync with CPU memory and can't be
    // reuploaded. It's a lot cheaper to upload some excess data than to catch
    // access violations - with 4 KB callbacks, 58410824 (being a
    // software-rendered game) runs at 4 FPS on Intel Core i7-3770, with 64 KB,
    // the CPU game code takes 3 ms to run per frame, but with 256 KB, it's
    // 0.7 ms.
    if (page_first & 63) {
      uint64_t gpu_written_start = system_page_flags_valid_and_gpu_written_[block_first];
      gpu_written_start &= (uint64_t(1) << (page_first & 63)) - 1;
      page_first = (page_first & ~uint32_t(63)) + (64 - rex::lzcnt(gpu_written_start));
    }
    if ((page_last & 63) != 63) {
      uint64_t gpu_written_end = system_page_flags_valid_and_gpu_written_[block_last];
      gpu_written_end &= ~((uint64_t(1) << ((page_last & 63) + 1)) - 1);
      page_last =
          (page_last & ~uint32_t(63)) + (std::max(rex::tzcnt(gpu_written_end), uint8_t(1)) - 1);
    }
  }

  if (REXCVAR_GET(debug_log_gpu_written_ranges)) {
    // A CPU write over pages the GPU wrote (resolve / memexport): memory being reused. Throttled to one
    // line per 64-page block per second.
    static std::map<uint32_t, uint64_t> last_logged;
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());
    for (uint32_t i = block_first; i <= block_last; ++i) {
      if (system_page_flags_valid_and_gpu_written_[i]) {
        uint64_t& last = last_logged[i];
        if (now - last >= 1000) {
          REXGPU_INFO("[cpu over gpu-written] {:08X}+{:X} (block {:08X})", physical_address_start,
                      length, i << (page_size_log2_ + 6));
        }
        last = now;
      }
    }
  }

  for (uint32_t i = block_first; i <= block_last; ++i) {
    uint64_t invalidate_bits = UINT64_MAX;
    if (i == block_first) {
      invalidate_bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
    }
    if (i == block_last && (page_last & 63) != 63) {
      invalidate_bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
    }
    system_page_flags_valid_[i] &= ~invalidate_bits;
    system_page_flags_valid_and_gpu_written_[i] &= ~invalidate_bits;
  }

  FireWatches(page_first, page_last, false);

  return std::make_pair(page_first << page_size_log2_, (page_last - page_first + 1)
                                                           << page_size_log2_);
}

bool SharedMemory::EnsureHostGpuMemoryAllocated(uint32_t start, uint32_t length) {
  if (host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX) {
    return true;
  }
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }
  uint32_t page_first = start >> page_size_log2_;
  uint32_t page_last = (start + length - 1) >> page_size_log2_;
  uint32_t allocation_first =
      page_first << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  uint32_t allocation_last =
      page_last << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  while (true) {
    std::pair<size_t, size_t> allocation_range =
        rex::bit::GetNextRangeUnset(host_gpu_memory_sparse_allocated_.data(), allocation_first,
                                    allocation_last - allocation_first + 1);
    if (!allocation_range.second) {
      break;
    }
    if (!AllocateSparseHostGpuMemoryRange(uint32_t(allocation_range.first),
                                          uint32_t(allocation_range.second))) {
      return false;
    }
    rex::bit::SetRange(host_gpu_memory_sparse_allocated_.data(), allocation_range.first,
                       allocation_range.second);
    ++host_gpu_memory_sparse_allocations_;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_allocations",
                      host_gpu_memory_sparse_allocations_);
    host_gpu_memory_sparse_used_bytes_ += uint32_t(allocation_range.second)
                                          << host_gpu_memory_sparse_granularity_log2_;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_used_mb",
                      (host_gpu_memory_sparse_used_bytes_ + ((1 << 20) - 1)) >> 20);
    allocation_first = uint32_t(allocation_range.first + allocation_range.second);
  }
  return true;
}

}  // namespace rex::graphics

REXCVAR_DEFINE_COMMAND_ARGS(debug_page_flags, rex::graphics::DebugPageFlagsCommandEntry, "GPU/Debug",
                            "Log the GPU copy's flags for guest pages: <hex address>,<hex length>[;...]");
