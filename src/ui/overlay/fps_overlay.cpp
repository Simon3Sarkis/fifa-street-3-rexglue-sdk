/**
 * @file        ui/overlay/fps_overlay.cpp
 *
 * @brief       The performance overlay: frame rate (Basic); frame time and its graph, CPU, GPU,
 *              RAM, VRAM, temperatures and power (Advanced), in the game's style and away from
 *              its HUD. See fps_overlay.h and perf_overlay.h.
 *
 * Data, all without new libraries: the presenter's guest frame statistics (frame rate, frame
 * time); Windows (GetSystemTimes for CPU use, the process's working set for RAM); DXGI's video
 * memory info for the adapter the game uses (VRAM); NVML loaded from the NVIDIA driver at run
 * time (GPU use, temperature, power); HWiNFO's shared memory when the player runs HWiNFO with
 * "Shared Memory Support" (CPU temperature and power). Anything missing shows "-". The values
 * are read on a thread of the overlay's own, a few times a second; the render thread only
 * copies them.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/ui/overlay/fps_overlay.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>
#include <rex/ui/overlay/perf_overlay.h>

REXCVAR_DEFINE_INT32(show_fps_counter_detail, 0, "UI",
                     "What the performance overlay shows: 0 = Basic (frame rate), 1 or 2 = "
                     "Advanced (also frame time and its graph, CPU, GPU, RAM, VRAM, temperatures, "
                     "power)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(perf_overlay_legacy, false, "UI",
                    "The old FPS counter (ImGui window, GPU wait / GPU time breakdown) instead of "
                    "the performance overlay")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(perf_overlay_interval_ms, 250, "UI",
                     "How often the performance overlay reads CPU, GPU and memory values (ms)")
    .range(100, 5000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(perf_overlay_corner, -1, "UI",
                     "Corner the performance overlay tries first: -1 = the game's theme, 0 top "
                     "right, 1 top left, 2 bottom right, 3 bottom left")
    .range(-1, 3)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(perf_overlay_show_hud_areas, false, "UI",
                    "Outline the HUD areas the game gives the performance overlay (to check "
                    "where it goes)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(perf_overlay_hwinfo_name, "Global\\HWiNFO_SENS_SM2", "UI",
                      "Name of HWiNFO's shared memory (CPU temperature and power)");

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#if REX_PLATFORM_WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_4.h>
#include <psapi.h>
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wsign-compare"
#endif
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <imstb_truetype.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace rex::ui {

namespace perf_overlay {
namespace {

struct Hooks {
  std::mutex mutex;
  Theme theme;
  FontCallback font_callback;
  std::shared_ptr<HudAreasCallback> hud_callback;
  // The font, once the sampling thread has asked the callback (nullptr = plain).
  uint64_t font_generation = 1;
  uint64_t font_loaded_generation = 0;
  std::shared_ptr<const Font> font;
};
Hooks& GetHooks() {
  static Hooks hooks;
  return hooks;
}

}  // namespace

void SetTheme(const Theme& theme) {
  Hooks& hooks = GetHooks();
  std::lock_guard lock(hooks.mutex);
  hooks.theme = theme;
}
Theme GetTheme() {
  Hooks& hooks = GetHooks();
  std::lock_guard lock(hooks.mutex);
  return hooks.theme;
}
void SetFontCallback(FontCallback callback) {
  Hooks& hooks = GetHooks();
  std::lock_guard lock(hooks.mutex);
  hooks.font_callback = std::move(callback);
  ++hooks.font_generation;
}
void SetHudAreasCallback(HudAreasCallback callback) {
  Hooks& hooks = GetHooks();
  std::lock_guard lock(hooks.mutex);
  hooks.hud_callback =
      callback ? std::make_shared<HudAreasCallback>(std::move(callback)) : nullptr;
}

}  // namespace perf_overlay

namespace {

using perf_overlay::Font;
using perf_overlay::Rect;
using perf_overlay::Theme;

ImU32 ToImColor(uint32_t rgba) {
  return IM_COL32((rgba >> 24) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF, rgba & 0xFF);
}

// ---------------------------------------------------------------------------------------------
// Values read off the render thread.

struct Sample {
  float cpu_percent = -1.0f;
  float cpu_temp = -1000.0f;
  float cpu_watts = -1.0f;
  float gpu_percent = -1.0f;
  float gpu_temp = -1000.0f;
  float gpu_watts = -1.0f;
  double ram_gb = -1.0;
  double vram_gb = -1.0;
};

#if REX_PLATFORM_WIN32
// NVML, loaded from the driver (no SDK, no import library).
struct Nvml {
  using Device = void*;
  struct Utilization {
    unsigned int gpu;
    unsigned int memory;
  };
  using InitFn = int (*)();
  using ShutdownFn = int (*)();
  using CountFn = int (*)(unsigned int*);
  using HandleFn = int (*)(unsigned int, Device*);
  using NameFn = int (*)(Device, char*, unsigned int);
  using UtilizationFn = int (*)(Device, Utilization*);
  using TemperatureFn = int (*)(Device, int, unsigned int*);
  using PowerFn = int (*)(Device, unsigned int*);

  HMODULE module = nullptr;
  ShutdownFn shutdown = nullptr;
  UtilizationFn utilization = nullptr;
  TemperatureFn temperature = nullptr;
  PowerFn power = nullptr;
  Device device = nullptr;

  // The NVML device named `adapter_name` (the DXGI adapter the game draws on), else the first.
  bool Load(const std::string& adapter_name) {
    module = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
      wchar_t path[MAX_PATH];
      DWORD n = GetEnvironmentVariableW(L"ProgramW6432", path, MAX_PATH);
      if (n && n < MAX_PATH - 64) {
        std::wstring full = std::wstring(path) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
        module = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      }
    }
    if (!module) {
      return false;
    }
    auto init = reinterpret_cast<InitFn>(GetProcAddress(module, "nvmlInit_v2"));
    shutdown = reinterpret_cast<ShutdownFn>(GetProcAddress(module, "nvmlShutdown"));
    auto count = reinterpret_cast<CountFn>(GetProcAddress(module, "nvmlDeviceGetCount_v2"));
    auto handle =
        reinterpret_cast<HandleFn>(GetProcAddress(module, "nvmlDeviceGetHandleByIndex_v2"));
    auto name = reinterpret_cast<NameFn>(GetProcAddress(module, "nvmlDeviceGetName"));
    utilization =
        reinterpret_cast<UtilizationFn>(GetProcAddress(module, "nvmlDeviceGetUtilizationRates"));
    temperature =
        reinterpret_cast<TemperatureFn>(GetProcAddress(module, "nvmlDeviceGetTemperature"));
    power = reinterpret_cast<PowerFn>(GetProcAddress(module, "nvmlDeviceGetPowerUsage"));
    if (!init || !shutdown || !count || !handle || init() != 0) {
      FreeLibrary(module);
      module = nullptr;
      return false;
    }
    unsigned int devices = 0;
    count(&devices);
    for (unsigned int i = 0; i < devices; ++i) {
      Device d = nullptr;
      if (handle(i, &d) != 0) {
        continue;
      }
      char device_name[96] = {};
      if (!device) {
        device = d;
      }
      if (name && name(d, device_name, sizeof(device_name)) == 0 && adapter_name == device_name) {
        device = d;
        break;
      }
    }
    if (!device) {
      Unload();
      return false;
    }
    return true;
  }
  void Unload() {
    if (module) {
      if (shutdown) {
        shutdown();
      }
      FreeLibrary(module);
      module = nullptr;
    }
    device = nullptr;
  }
};

// HWiNFO's sensor shared memory (HWiNFO_SENSORS_SHARED_MEM2, packed): read by offsets.
class HwInfo {
 public:
  ~HwInfo() { Close(); }
  // CPU temperature (C) and package power (W) from HWiNFO's readings, or false.
  bool Read(float& temp, float& watts) {
    const auto now = std::chrono::steady_clock::now();
    if (!view_ && now >= next_try_) {
      next_try_ = now + std::chrono::seconds(5);
      Open();
    }
    if (!view_) {
      return false;
    }
    const auto* base = static_cast<const uint8_t*>(view_);
    auto u32 = [&](size_t offset) {
      uint32_t v;
      std::memcpy(&v, base + offset, 4);
      return v;
    };
    if (size_ < 48 || u32(0) != 0x53695748u) {  // 'HWiS'; 'DEAD' when HWiNFO stopped sharing
      Close();
      return false;
    }
    const size_t offset = u32(32), element = u32(36), count = u32(40);
    if (element < 292 || offset > size_ || count > (size_ - offset) / element) {
      return false;
    }
    // Most specific label first: AMD, Intel, then general ones.
    static constexpr const char* kTemps[] = {"CPU (Tctl/Tdie)", "CPU Package", "CPU (Tctl)",
                                             "CPU Die (average)", "Core Max", "CPU"};
    static constexpr const char* kPowers[] = {"CPU Package Power", "CPU PPT", "CPU Power"};
    int best_temp = int(std::size(kTemps)), best_power = int(std::size(kPowers));
    temp = -1000.0f;
    watts = -1.0f;
    for (size_t i = 0; i < count; ++i) {
      const uint8_t* r = base + offset + i * element;
      uint32_t type;
      std::memcpy(&type, r, 4);
      if (type != 1 && type != 5) {  // SENSOR_TYPE_TEMP, SENSOR_TYPE_POWER
        continue;
      }
      char label[129];
      std::memcpy(label, r + 12, 128);  // szLabelOrig
      label[128] = '\0';
      double value;
      std::memcpy(&value, r + 284, 8);
      if (type == 1) {
        for (int k = 0; k < best_temp; ++k) {
          if (std::strcmp(label, kTemps[k]) == 0) {
            best_temp = k;
            temp = float(value);
          }
        }
      } else {
        for (int k = 0; k < best_power; ++k) {
          if (std::strcmp(label, kPowers[k]) == 0) {
            best_power = k;
            watts = float(value);
          }
        }
      }
    }
    return best_temp < int(std::size(kTemps)) || best_power < int(std::size(kPowers));
  }

 private:
  void Open() {
    const std::string name = REXCVAR_GET(perf_overlay_hwinfo_name);
    if (name.empty()) {
      return;
    }
    std::wstring wide(name.begin(), name.end());
    mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, wide.c_str());
    if (!mapping_) {
      return;
    }
    view_ = MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
    MEMORY_BASIC_INFORMATION info = {};
    if (!view_ || !VirtualQuery(view_, &info, sizeof(info))) {
      Close();
      return;
    }
    size_ = info.RegionSize;
    REXLOG_INFO("Performance overlay: reading CPU temperature and power from HWiNFO ({})", name);
  }
  void Close() {
    if (view_) {
      UnmapViewOfFile(view_);
      view_ = nullptr;
    }
    if (mapping_) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
    }
    size_ = 0;
  }
  HANDLE mapping_ = nullptr;
  const void* view_ = nullptr;
  size_t size_ = 0;
  std::chrono::steady_clock::time_point next_try_{};
};
#endif  // REX_PLATFORM_WIN32

// Reads the values on its own thread while the overlay exists; also asks the game for its font.
class Sampler {
 public:
  Sampler() : thread_([this] { Run(); }) {}
  ~Sampler() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
  }
  void SetAdvanced(bool advanced) {
    if (advanced_.exchange(advanced) != advanced && advanced) {
      wake_.notify_all();
    }
  }
  Sample Latest() {
    std::lock_guard lock(mutex_);
    return latest_;
  }

 private:
  void Run() {
    LoadFont();
#if REX_PLATFORM_WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    uint64_t samples = 0, sample_us_total = 0;
    std::unique_lock lock(mutex_);
    while (!stop_) {
      if (advanced_.load()) {
        lock.unlock();
        const auto start = std::chrono::steady_clock::now();
        Sample sample = Read();
        const auto us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
        if (samples < 20) {
          sample_us_total += us;
          if (++samples == 20) {
            REXLOG_INFO(
                "Performance overlay: reading the values takes {} us on its thread (average of "
                "20; GPU {}, CPU temperature / power {})",
                sample_us_total / 20, gpu_source_, hwinfo_seen_ ? "HWiNFO" : "none");
          }
        }
        lock.lock();
        latest_ = sample;
      }
      LoadFont();
      wake_.wait_for(lock, std::chrono::milliseconds(REXCVAR_GET(perf_overlay_interval_ms)),
                     [this] { return stop_; });
    }
    lock.unlock();
#if REX_PLATFORM_WIN32
    nvml_.Unload();
    for (auto& a : adapters_) {
      a.adapter->Release();
    }
    adapters_.clear();
#endif
  }

  // The game's font, once per callback (cached for later overlays).
  void LoadFont() {
    auto& hooks = perf_overlay::GetHooks();
    perf_overlay::FontCallback callback;
    uint64_t generation;
    {
      std::lock_guard lock(hooks.mutex);
      if (hooks.font_loaded_generation == hooks.font_generation) {
        return;
      }
      generation = hooks.font_generation;
      callback = hooks.font_callback;
    }
    if (generation != font_generation_) {
      font_generation_ = generation;
      font_attempts_ = 0;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < font_next_try_) {
      return;
    }
    std::shared_ptr<Font> font;
    if (callback) {
      auto f = std::make_shared<Font>();
      bool ok = false;
      try {
        ok = callback(*f);
      } catch (...) {
        ok = false;
      }
      const bool bitmap = !f->atlas.empty() && f->atlas_width > 0 && f->atlas_height > 0 &&
                          f->atlas.size() >= size_t(f->atlas_width) * f->atlas_height &&
                          f->pixel_size > 0.0f && !f->glyphs.empty();
      const bool outlines = !f->outlines.empty() && f->ascent + f->descent > 0.0f;
      if (ok && (bitmap || outlines || !f->ttf.empty())) {
        REXLOG_INFO("Performance overlay: the game's font {} ({})", f->name,
                    bitmap     ? fmt::format("{} glyphs, {} px", f->glyphs.size(), f->pixel_size)
                    : outlines ? fmt::format("{} outlines", f->outlines.size())
                               : fmt::format("TrueType, {} bytes", f->ttf.size()));
        font = std::move(f);
      } else if (++font_attempts_ < 12) {
        // The game's files may not be there yet (the overlay can show before the game starts).
        font_next_try_ = now + std::chrono::seconds(5);
        return;
      } else {
        REXLOG_INFO("Performance overlay: the game's font isn't available, plain font");
      }
    }
    std::lock_guard lock(hooks.mutex);
    if (hooks.font_generation == generation) {
      hooks.font = std::move(font);
      hooks.font_loaded_generation = generation;
    }
  }

  Sample Read() {
    Sample s;
#if REX_PLATFORM_WIN32
    FILETIME idle, kernel, user;
    if (GetSystemTimes(&idle, &kernel, &user)) {
      auto u64 = [](const FILETIME& t) {
        return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
      };
      const uint64_t i = u64(idle), total = u64(kernel) + u64(user);  // kernel includes idle
      if (last_total_ && total > last_total_) {
        const double busy = 1.0 - double(i - last_idle_) / double(total - last_total_);
        s.cpu_percent = float(std::clamp(busy, 0.0, 1.0) * 100.0);
      }
      last_idle_ = i;
      last_total_ = total;
    }
    PROCESS_MEMORY_COUNTERS memory = {};
    memory.cb = sizeof(memory);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
      s.ram_gb = double(memory.WorkingSetSize) / (1024.0 * 1024.0 * 1024.0);
    }
    // VRAM: this process's use of the adapter it uses most (the one the game draws on).
    if (!adapters_tried_) {
      adapters_tried_ = true;
      IDXGIFactory1* factory = nullptr;
      if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        IDXGIAdapter1* adapter1 = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter1) != DXGI_ERROR_NOT_FOUND; ++i) {
          DXGI_ADAPTER_DESC1 desc;
          IDXGIAdapter3* adapter3 = nullptr;
          if (SUCCEEDED(adapter1->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
              SUCCEEDED(adapter1->QueryInterface(IID_PPV_ARGS(&adapter3)))) {
            std::string name;
            for (const wchar_t* c = desc.Description; *c; ++c) {
              name.push_back(*c < 128 ? char(*c) : '?');
            }
            adapters_.push_back({adapter3, desc.VendorId, std::move(name)});
          }
          adapter1->Release();
        }
        factory->Release();
      }
    }
    const Adapter* used = nullptr;
    uint64_t used_bytes = 0;
    for (const Adapter& a : adapters_) {
      DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
      if (SUCCEEDED(a.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) &&
          (!used || info.CurrentUsage > used_bytes)) {
        used = &a;
        used_bytes = info.CurrentUsage;
      }
    }
    if (used && used_bytes) {
      s.vram_gb = double(used_bytes) / (1024.0 * 1024.0 * 1024.0);
      if (used->vendor == 0x10DE && !nvml_tried_) {  // NVIDIA
        nvml_tried_ = true;
        if (nvml_.Load(used->name)) {
          gpu_source_ = "NVML";
          REXLOG_INFO("Performance overlay: GPU values from NVML ({})", used->name);
        }
      }
    }
    if (nvml_.device) {
      Nvml::Utilization u = {};
      unsigned int value = 0;
      if (nvml_.utilization && nvml_.utilization(nvml_.device, &u) == 0) {
        s.gpu_percent = float(u.gpu);
      }
      if (nvml_.temperature && nvml_.temperature(nvml_.device, 0, &value) == 0) {
        s.gpu_temp = float(value);
      }
      if (nvml_.power && nvml_.power(nvml_.device, &value) == 0) {
        s.gpu_watts = float(value) / 1000.0f;
      }
    }
    float temp, watts;
    if (hwinfo_.Read(temp, watts)) {
      hwinfo_seen_ = true;
      s.cpu_temp = temp;
      s.cpu_watts = watts;
    }
#endif
    return s;
  }

  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  std::atomic<bool> advanced_{false};
  Sample latest_;
  const char* gpu_source_ = "none";
  uint64_t font_generation_ = 0;
  int font_attempts_ = 0;
  std::chrono::steady_clock::time_point font_next_try_{};
  bool hwinfo_seen_ = false;
#if REX_PLATFORM_WIN32
  struct Adapter {
    IDXGIAdapter3* adapter;
    uint32_t vendor;
    std::string name;
  };
  std::vector<Adapter> adapters_;
  bool adapters_tried_ = false;
  Nvml nvml_;
  bool nvml_tried_ = false;
  HwInfo hwinfo_;
  uint64_t last_idle_ = 0, last_total_ = 0;
#endif
  std::thread thread_;  // last: starts after the members above exist
};

// ---------------------------------------------------------------------------------------------
// Text in the game's font (a bitmap atlas: the game's own, or a TrueType one drawn at the size
// needed), or the plain UI font.

struct GlyphSet {
  std::unique_ptr<ImmediateTexture> texture;
  float width = 0.0f, height = 0.0f;
  float pixel_size = 0.0f;
  std::unordered_map<uint32_t, Font::Glyph> glyphs;
};

std::unique_ptr<GlyphSet> MakeGlyphSet(ImmediateDrawer* drawer, const Font& font) {
  if (!drawer || font.atlas.empty()) {
    return nullptr;
  }
  std::vector<uint8_t> rgba(size_t(font.atlas_width) * font.atlas_height * 4);
  for (size_t i = 0, n = size_t(font.atlas_width) * font.atlas_height; i < n; ++i) {
    rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 255;
    rgba[i * 4 + 3] = font.atlas[i];
  }
  auto set = std::make_unique<GlyphSet>();
  set->texture = drawer->CreateTexture(uint32_t(font.atlas_width), uint32_t(font.atlas_height),
                                       ImmediateTextureFilter::kLinear, false, rgba.data());
  if (!set->texture) {
    return nullptr;
  }
  set->width = float(font.atlas_width);
  set->height = float(font.atlas_height);
  set->pixel_size = font.pixel_size;
  for (const Font::Glyph& g : font.glyphs) {
    set->glyphs[g.codepoint] = g;
  }
  return set;
}

// The characters the overlay writes, drawn from a TrueType font at `pixel_size`.
bool RasterizeTrueType(const std::vector<uint8_t>& ttf, float pixel_size, Font& out) {
  stbtt_fontinfo info;
  const int offset = stbtt_GetFontOffsetForIndex(ttf.data(), 0);
  if (offset < 0 || !stbtt_InitFont(&info, ttf.data(), offset)) {
    return false;
  }
  const float scale = stbtt_ScaleForPixelHeight(&info, pixel_size);
  int ascent, descent, line_gap;
  stbtt_GetFontVMetrics(&info, &ascent, &descent, &line_gap);
  std::vector<uint32_t> codepoints;
  for (uint32_t c = 32; c < 127; ++c) {
    codepoints.push_back(c);
  }
  codepoints.push_back(0xB0);  // degree sign
  const int width = 512;
  int x = 1, y = 1, row = 0;
  out.atlas_width = width;
  out.atlas_height = 0;
  struct Pending {
    int glyph;
    Font::Glyph g;
  };
  std::vector<Pending> pending;
  for (uint32_t c : codepoints) {
    const int glyph = stbtt_FindGlyphIndex(&info, int(c));
    if (!glyph && c != ' ') {
      continue;
    }
    int advance, lsb, x0, y0, x1, y1;
    stbtt_GetGlyphHMetrics(&info, glyph, &advance, &lsb);
    stbtt_GetGlyphBitmapBox(&info, glyph, scale, scale, &x0, &y0, &x1, &y1);
    Font::Glyph g;
    g.codepoint = c;
    g.width = x1 - x0;
    g.height = y1 - y0;
    if (x + g.width + 1 > width) {
      x = 1;
      y += row + 1;
      row = 0;
    }
    g.x = x;
    g.y = y;
    g.offset_x = float(x0);
    g.offset_y = float(ascent) * scale + float(y0);
    g.advance = float(advance) * scale;
    x += g.width + 1;
    row = std::max(row, g.height);
    pending.push_back({glyph, g});
  }
  out.atlas_height = y + row + 1;
  out.atlas.assign(size_t(out.atlas_width) * out.atlas_height, 0);
  for (const Pending& p : pending) {
    if (p.g.width > 0 && p.g.height > 0) {
      stbtt_MakeGlyphBitmap(&info, out.atlas.data() + size_t(p.g.y) * width + p.g.x, p.g.width,
                            p.g.height, width, scale, scale, p.glyph);
    }
    out.glyphs.push_back(p.g);
  }
  out.pixel_size = float(ascent - descent) * scale;
  return !out.glyphs.empty();
}

// Outlines (font units, y down, baseline 0) drawn at `pixel_size` (the line: ascent + descent):
// curves split into lines, each pixel row sampled on 5 lines, spans covered exactly across.
bool RasterizeOutlines(const Font& font, float pixel_size, Font& out) {
  const float scale = pixel_size / (font.ascent + font.descent);
  const float top = font.ascent * scale;  // baseline below the line's top
  constexpr int kRows = 5;
  const int width = 512;
  int x = 1, y = 1, row = 0;
  struct Edge {
    float x0, y0, x1, y1;
  };
  struct Placed {
    std::vector<Edge> edges;
    int bx, by;  // the glyph's pixel box's top left, relative to pen and line top
  };
  std::vector<Placed> placed;
  out.atlas_width = width;
  for (const Font::Outline& o : font.outlines) {
    Placed p;
    float minx = FLT_MAX, miny = FLT_MAX, maxx = -FLT_MAX, maxy = -FLT_MAX;
    for (const auto& contour : o.contours) {
      if (contour.size() < 2) {
        continue;
      }
      // Points in pixels; a control point makes a curve from the point before to the one after.
      auto px = [&](const Font::OutlinePoint& q) {
        return ImVec2(q.x * scale, q.y * scale + top);
      };
      ImVec2 start = px(contour[0]), pen = start;
      auto line_to = [&](ImVec2 to) {
        p.edges.push_back({pen.x, pen.y, to.x, to.y});
        pen = to;
      };
      for (size_t i = 1; i < contour.size(); ++i) {
        if (contour[i].control && i + 1 < contour.size()) {
          const ImVec2 c = px(contour[i]), a = px(contour[i + 1]);
          const float len = std::abs(c.x - pen.x) + std::abs(c.y - pen.y) + std::abs(a.x - c.x) +
                            std::abs(a.y - c.y);
          const int steps = std::clamp(int(len / 2.0f), 2, 16);
          const ImVec2 from = pen;
          for (int k = 1; k <= steps; ++k) {
            const float t = float(k) / steps, u = 1.0f - t;
            line_to(ImVec2(u * u * from.x + 2 * u * t * c.x + t * t * a.x,
                           u * u * from.y + 2 * u * t * c.y + t * t * a.y));
          }
          ++i;
        } else {
          line_to(px(contour[i]));
        }
      }
      line_to(start);
    }
    for (const Edge& e : p.edges) {
      minx = std::min({minx, e.x0, e.x1});
      maxx = std::max({maxx, e.x0, e.x1});
      miny = std::min({miny, e.y0, e.y1});
      maxy = std::max({maxy, e.y0, e.y1});
    }
    Font::Glyph g;
    g.codepoint = o.codepoint;
    g.advance = o.advance * scale;
    if (!p.edges.empty()) {
      p.bx = int(std::floor(minx));
      p.by = int(std::floor(miny));
      g.width = int(std::ceil(maxx)) - p.bx;
      g.height = int(std::ceil(maxy)) - p.by;
      g.offset_x = float(p.bx);
      g.offset_y = float(p.by);
      if (x + g.width + 1 > width) {
        x = 1;
        y += row + 1;
        row = 0;
      }
      g.x = x;
      g.y = y;
      x += g.width + 1;
      row = std::max(row, g.height);
    }
    out.glyphs.push_back(g);
    placed.push_back(std::move(p));
  }
  out.atlas_height = y + row + 1;
  out.atlas.assign(size_t(out.atlas_width) * out.atlas_height, 0);
  std::vector<float> coverage;
  std::vector<std::pair<float, int>> crossings;
  for (size_t gi = 0; gi < out.glyphs.size(); ++gi) {
    const Font::Glyph& g = out.glyphs[gi];
    const Placed& p = placed[gi];
    if (g.width <= 0 || g.height <= 0) {
      continue;
    }
    for (int r = 0; r < g.height; ++r) {
      coverage.assign(size_t(g.width) + 1, 0.0f);
      for (int sub = 0; sub < kRows; ++sub) {
        const float sy = float(p.by + r) + (sub + 0.5f) / kRows;
        crossings.clear();
        for (const Edge& e : p.edges) {
          if ((e.y0 <= sy) == (e.y1 <= sy)) {
            continue;
          }
          const float t = (sy - e.y0) / (e.y1 - e.y0);
          crossings.emplace_back(e.x0 + t * (e.x1 - e.x0) - float(p.bx), e.y1 > e.y0 ? 1 : -1);
        }
        std::sort(crossings.begin(), crossings.end());
        int winding = 0;
        for (size_t c = 0; c + 1 < crossings.size(); ++c) {
          winding += crossings[c].second;
          const bool inside = font.even_odd ? ((c + 1) & 1) != 0 : winding != 0;
          if (!inside) {
            continue;
          }
          const float a = std::clamp(crossings[c].first, 0.0f, float(g.width));
          const float b = std::clamp(crossings[c + 1].first, 0.0f, float(g.width));
          for (int px = int(a); px < g.width && float(px) < b; ++px) {
            coverage[px] += (std::min(b, float(px + 1)) - std::max(a, float(px))) / kRows;
          }
        }
      }
      uint8_t* dst = out.atlas.data() + size_t(g.y + r) * width + g.x;
      for (int c = 0; c < g.width; ++c) {
        dst[c] = uint8_t(std::clamp(coverage[c], 0.0f, 1.0f) * 255.0f + 0.5f);
      }
    }
  }
  out.pixel_size = pixel_size;
  return !out.glyphs.empty();
}

// A font drawn at `pixel_size`: TrueType or outlines.
bool RasterizeFont(const Font& font, float pixel_size, Font& out) {
  if (!font.outlines.empty()) {
    return RasterizeOutlines(font, pixel_size, out);
  }
  return !font.ttf.empty() && RasterizeTrueType(font.ttf, pixel_size, out);
}

uint32_t NextCodepoint(std::string_view text, size_t& i) {
  const auto c = uint8_t(text[i++]);
  if (c < 0x80) {
    return c;
  }
  int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
  uint32_t cp = c & (0x3F >> extra);
  while (extra-- > 0 && i < text.size()) {
    cp = (cp << 6) | (uint8_t(text[i++]) & 0x3F);
  }
  return cp;
}

struct TextFont {
  const GlyphSet* set = nullptr;  // nullptr: plain font only
  ImFont* plain = nullptr;
  float size = 16.0f;

  // The degree sign is drawn as a ring sized from the digits (game fonts often have none, or a
  // small one with a wide advance): its top at the digits' top, its diameter a third of their
  // height, close to the digit before it and the "C" after it.
  struct Degree {
    float top, diameter, stroke, advance;
  };
  Degree DegreeMetrics() const {
    float top = size * 0.2f, height = size * 0.7f;
    if (set) {
      if (auto it = set->glyphs.find('0'); it != set->glyphs.end() && it->second.height > 0) {
        const float k = size / set->pixel_size;
        top = it->second.offset_y * k;
        height = it->second.height * k;
      }
    }
    const float diameter = std::max(3.0f, height * 0.34f);
    const float stroke = std::max(1.0f, diameter * 0.22f);
    return {top, diameter, stroke, diameter + std::max(1.0f, size * 0.06f)};
  }

  float Width(std::string_view text) const {
    float w = 0.0f;
    for (size_t i = 0; i < text.size();) {
      const size_t start = i;
      const uint32_t cp = NextCodepoint(text, i);
      if (cp == 0xB0) {
        w += DegreeMetrics().advance;
        continue;
      }
      if (set) {
        if (auto it = set->glyphs.find(cp); it != set->glyphs.end()) {
          w += it->second.advance * size / set->pixel_size;
          continue;
        }
      }
      w += plain ? plain->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data() + start, text.data() + i).x
                 : 0.0f;
    }
    return w;
  }
  void Draw(ImDrawList* list, float x, float y, ImU32 color, std::string_view text) const {
    x = std::round(x);
    y = std::round(y);
    for (size_t i = 0; i < text.size();) {
      const size_t start = i;
      const uint32_t cp = NextCodepoint(text, i);
      if (cp == 0xB0) {
        const Degree d = DegreeMetrics();
        const float r = d.diameter * 0.5f;
        list->AddCircle(ImVec2(x + r, y + d.top + r), r - d.stroke * 0.5f, color, 0,
                        d.stroke);
        x += d.advance;
        continue;
      }
      if (set) {
        if (auto it = set->glyphs.find(cp); it != set->glyphs.end()) {
          const Font::Glyph& g = it->second;
          const float k = size / set->pixel_size;
          if (g.width > 0 && g.height > 0) {
            const ImVec2 p0(x + g.offset_x * k, y + g.offset_y * k);
            const ImVec2 p1(p0.x + g.width * k, p0.y + g.height * k);
            list->AddImage(reinterpret_cast<ImTextureID>(set->texture.get()), p0, p1,
                           ImVec2(g.x / set->width, g.y / set->height),
                           ImVec2((g.x + g.width) / set->width, (g.y + g.height) / set->height),
                           color);
          }
          x += g.advance * k;
          continue;
        }
      }
      if (plain) {
        list->AddText(plain, size, ImVec2(x, y), color, text.data() + start, text.data() + i);
        x += plain->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data() + start, text.data() + i).x;
      }
    }
  }
};

float Overlap(const Rect& a, const Rect& b) {
  const float w = std::min(a.x1, b.x1) - std::max(a.x0, b.x0);
  const float h = std::min(a.y1, b.y1) - std::max(a.y0, b.y0);
  return w > 0.0f && h > 0.0f ? w * h : 0.0f;
}

std::string Upper(std::string s, bool upper) {
  if (upper) {
    for (char& c : s) {
      if (c >= 'a' && c <= 'z') {
        c = char(c - 'a' + 'A');
      }
    }
  }
  return s;
}

}  // namespace

struct FpsOverlayDialog::State {
  Sampler sampler;
  // Frame times (ms), newest last, from the presenter's guest frame count.
  std::array<float, 600> history{};
  size_t history_head = 0, history_count = 0;
  uint64_t last_frame_count = 0;
  std::chrono::steady_clock::time_point last_frame_time{};
  float target_ms = 1000.0f / 60.0f;
  int frames_until_target_check = 0;
  // The game's font as drawn: its atlas, or a TrueType one at two sizes.
  uint64_t font_generation = 0;
  std::shared_ptr<const Font> font;
  std::unique_ptr<GlyphSet> head_font, body_font;
  float big_px = 0.0f, small_px = 0.0f;
  std::vector<Rect> areas;
};

FpsOverlayDialog::FpsOverlayDialog(ImGuiDrawer* imgui_drawer, const Presenter* presenter)
    : ImGuiDialog(imgui_drawer), presenter_(presenter), state_(std::make_unique<State>()) {}

FpsOverlayDialog::~FpsOverlayDialog() = default;

void FpsOverlayDialog::OnDraw(ImGuiIO& io) {
  if (REXCVAR_GET(perf_overlay_legacy)) {
    DrawLegacy(io);
    return;
  }
  State& st = *state_;
  Presenter::GuestFrameStats stats;
  if (presenter_) {
    stats = presenter_->GetGuestFrameStats();
  }
  const bool advanced = REXCVAR_GET(show_fps_counter_detail) >= 1;
  st.sampler.SetAdvanced(advanced);

  // Frame times: the time since the last guest frame, split over the frames since.
  const auto now = std::chrono::steady_clock::now();
  if (stats.frame_count != st.last_frame_count) {
    if (st.last_frame_count && stats.frame_count > st.last_frame_count) {
      const uint64_t frames = std::min<uint64_t>(stats.frame_count - st.last_frame_count, 8);
      const float ms =
          std::chrono::duration<float, std::milli>(now - st.last_frame_time).count() / frames;
      for (uint64_t i = 0; i < frames; ++i) {
        st.history[st.history_head] = ms;
        st.history_head = (st.history_head + 1) % st.history.size();
        st.history_count = std::min(st.history_count + 1, st.history.size());
      }
    }
    st.last_frame_count = stats.frame_count;
    st.last_frame_time = now;
  }
  // The usual frame time (the median of the last 2 s, at least the display refresh interval):
  // the graph's reference line; frames over twice it count as slow.
  if (--st.frames_until_target_check <= 0) {
    st.frames_until_target_check = 30;
    const std::string rate = rex::cvar::GetFlagByName("video_mode_refresh_rate");
    const double hz = rate.empty() ? 60.0 : std::atof(rate.c_str());
    const float refresh_ms = float(1000.0 / std::clamp(hz > 0.0 ? hz : 60.0, 24.0, 480.0));
    const size_t n = std::min<size_t>(st.history_count, 120);
    float median = 0.0f;
    if (n) {
      std::array<float, 120> recent;
      for (size_t i = 0; i < n; ++i) {
        recent[i] = st.history[(st.history_head + st.history.size() - n + i) % st.history.size()];
      }
      std::nth_element(recent.begin(), recent.begin() + n / 2, recent.begin() + n);
      median = recent[n / 2];
    }
    st.target_ms = std::max(refresh_ms, median);
  }

  // The game's hooks.
  Theme theme;
  std::shared_ptr<perf_overlay::HudAreasCallback> hud;
  {
    auto& hooks = perf_overlay::GetHooks();
    std::lock_guard lock(hooks.mutex);
    theme = hooks.theme;
    hud = hooks.hud_callback;
    if (st.font_generation != hooks.font_loaded_generation) {
      st.font_generation = hooks.font_loaded_generation;
      st.font = hooks.font;
      st.head_font.reset();
      st.body_font.reset();
      st.big_px = st.small_px = 0.0f;
    }
  }
  const float out_w = io.DisplaySize.x, out_h = io.DisplaySize.y;
  if (out_w <= 0.0f || out_h <= 0.0f) {
    return;
  }
  const float scale = out_h / 1080.0f;
  const float big_size = std::max(8.0f, std::round(theme.text_size * scale));
  const float small_size = std::max(7.0f, std::round(theme.small_text_size * scale));
  ImmediateDrawer* immediate = imgui_drawer() ? imgui_drawer()->immediate_drawer() : nullptr;
  if (st.font) {
    if (!st.font->atlas.empty()) {
      if (!st.head_font) {
        st.head_font = MakeGlyphSet(immediate, *st.font);
      }
    } else {
      if (st.big_px != big_size) {
        Font raster;
        st.head_font = RasterizeFont(*st.font, big_size, raster) ? MakeGlyphSet(immediate, raster)
                                                           : nullptr;
        st.big_px = big_size;
      }
      if (advanced && st.small_px != small_size) {
        Font raster;
        st.body_font = RasterizeFont(*st.font, small_size, raster) ? MakeGlyphSet(immediate, raster)
                                                               : nullptr;
        st.small_px = small_size;
      }
    }
  }
  ImFont* plain = imgui_drawer() && imgui_drawer()->ui_font_semibold()
                      ? imgui_drawer()->ui_font_semibold()
                      : ImGui::GetFont();
  TextFont head_font{st.head_font.get(), plain, big_size};
  TextFont body_font{st.body_font ? st.body_font.get() : st.head_font.get(), plain, small_size};
  const bool up = theme.uppercase;
  const ImU32 text_color = ToImColor(theme.text), label_color = ToImColor(theme.label);

  // Contents.
  const bool have_fps = stats.frame_count > 0 && stats.fps > 0.0;
  const std::string fps = have_fps ? fmt::format("{:.0f}", stats.fps) : "-";
  const std::string fps_unit = Upper(" FPS", up);
  const std::string ms = have_fps ? fmt::format("{:.1f}", stats.frame_time_ms) : "-";
  const std::string ms_unit = Upper(" ms", up);
  const float pad_x = std::round(theme.padding_x * scale);
  const float pad_y = std::round(theme.padding_y * scale);
  const float gap = std::round(theme.line_gap * scale);
  const float col_gap = std::round(8.0f * scale);
  const float graph_w = std::round(theme.graph_width * scale);
  const float graph_h = std::round(theme.graph_height * scale);
  struct Row {
    std::string cells[4];
  };
  std::vector<Row> rows;
  float col_w[4] = {};
  // The one-line layout: text pieces (value or label) and the graph, left to right.
  struct Piece {
    std::string text;
    bool label = false;
    bool graph = false;
    float space = 0.0f;  // before it
  };
  std::vector<Piece> line_pieces;
  if (advanced) {
    const Sample s = st.sampler.Latest();
    auto pct = [](float v) { return v >= 0.0f ? fmt::format("{:.0f}%", v) : std::string("-"); };
    auto deg = [](float v) {
      return v > -1000.0f ? fmt::format("{:.0f}\xC2\xB0" "C", v) : std::string("-");
    };
    auto watts = [](float v) {
      return v >= 0.0f ? fmt::format("{:.0f} W", v) : std::string("-");
    };
    auto gb = [](double v) { return v >= 0.0 ? fmt::format("{:.1f} GB", v) : std::string("-"); };
    rows.push_back({Upper("CPU", up), pct(s.cpu_percent), deg(s.cpu_temp), watts(s.cpu_watts)});
    rows.push_back({Upper("GPU", up), pct(s.gpu_percent), deg(s.gpu_temp), watts(s.gpu_watts)});
    rows.push_back({Upper("RAM", up), gb(s.ram_gb), Upper("VRAM", up), gb(s.vram_gb)});
    for (const Row& r : rows) {
      for (int c = 0; c < 4; ++c) {
        col_w[c] = std::max(col_w[c], body_font.Width(r.cells[c]));
      }
    }
    const float wide = col_gap * 2.0f;
    line_pieces = {{fps}, {fps_unit, true}, {ms, false, false, wide}, {ms_unit, true},
                   {"", false, true, wide}};
    for (int r = 0; r < 2; ++r) {
      line_pieces.push_back({rows[r].cells[0] + " ", true, false, wide});
      line_pieces.push_back({rows[r].cells[1]});
      for (int c = 2; c < 4; ++c) {
        if (rows[r].cells[c] != "-") {  // a value this PC doesn't give is left out of the line
          line_pieces.push_back({rows[r].cells[c], false, false, col_gap});
        }
      }
    }
    line_pieces.push_back({rows[2].cells[0] + " ", true, false, wide});
    line_pieces.push_back({rows[2].cells[1]});
    line_pieces.push_back({rows[2].cells[2] + " ", true, false, wide});
    line_pieces.push_back({rows[2].cells[3]});
  }
  const float line_graph_w = std::round(graph_w * 0.5f);

  // The layouts, in the order they are tried: Basic is one line; Advanced is a column (frame
  // rate and time, the graph, the table) or, when no corner is free for that, one line at the
  // small size (fits the strips HUDs leave along the screen's edges).
  enum class Layout { kBasic, kColumn, kLine };
  struct Candidate {
    Layout layout;
    float w, h;
  };
  std::vector<Candidate> candidates;
  if (!advanced) {
    candidates.push_back({Layout::kBasic, head_font.Width(fps) + head_font.Width(fps_unit), big_size});
  } else {
    const float table_w = col_w[0] + col_w[1] + col_w[2] + col_w[3] + 3 * col_gap;
    const float first_w = head_font.Width(fps) + head_font.Width(fps_unit) + col_gap * 2 +
                          head_font.Width(ms) + head_font.Width(ms_unit);
    candidates.push_back({Layout::kColumn, std::max({table_w, first_w, graph_w}),
                          big_size + gap + graph_h + gap +
                              float(rows.size()) * (small_size + gap) - gap});
    float line_w = 0.0f;
    for (const Piece& piece : line_pieces) {
      line_w += piece.space + (piece.graph ? line_graph_w : body_font.Width(piece.text));
    }
    candidates.push_back({Layout::kLine, line_w, small_size});
  }

  // Where: the first layout and corner (the game's corner first) that no HUD area covers; if
  // none is free, the one covering least.
  perf_overlay::Screen screen;
  screen.output_width = out_w;
  screen.output_height = out_h;
  screen.picture = {0.0f, 0.0f, out_w, out_h};
  if (presenter_) {
    const auto pr = presenter_->GetLastGuestOutputPaintRect();
    if (pr.width && pr.height) {
      screen.picture = {float(pr.x), float(pr.y), float(pr.x) + float(pr.width),
                        float(pr.y) + float(pr.height)};
    }
  }
  st.areas.clear();
  if (hud && *hud) {
    (*hud)(screen, st.areas);
  }
  const float margin = std::round(theme.margin * scale);
  int first = REXCVAR_GET(perf_overlay_corner);
  if (first < 0 || first > 3) {
    first = std::clamp(theme.corner, 0, 3);
  }
  int order[4] = {first, 0, 1, 2};
  for (int i = 1, next = 0; i < 4; ++next) {
    if (next != first) {
      order[i++] = next;
    }
  }
  auto corner_box = [&](int c, float w, float h) -> Rect {
    w = std::ceil(w + 2 * pad_x);
    h = std::ceil(h + 2 * pad_y);
    const float x0 = (c == 0 || c == 2) ? out_w - margin - w : margin;
    const float y0 = (c == 0 || c == 1) ? margin : out_h - margin - h;
    return {x0, y0, x0 + w, y0 + h};
  };
  Rect box{};
  Layout layout = candidates[0].layout;
  float least = FLT_MAX;
  bool found = false;
  for (const Candidate& cand : candidates) {
    for (int c : order) {
      Rect r = corner_box(c, cand.w, cand.h);
      const Rect placed = r;
      r.x0 -= margin * 0.5f;
      r.y0 -= margin * 0.5f;
      r.x1 += margin * 0.5f;
      r.y1 += margin * 0.5f;
      float covered = 0.0f;
      for (const Rect& a : st.areas) {
        covered += Overlap(r, a);
      }
      if (covered < least) {
        least = covered;
        box = placed;
        layout = cand.layout;
      }
      if (covered == 0.0f) {
        found = true;
        break;
      }
    }
    if (found) {
      break;
    }
  }

  // Draw.
  ImDrawList* list = ImGui::GetForegroundDrawList();
  if (REXCVAR_GET(perf_overlay_show_hud_areas)) {
    for (const Rect& a : st.areas) {
      list->AddRect(ImVec2(a.x0, a.y0), ImVec2(a.x1, a.y1), IM_COL32(255, 0, 255, 255), 0.0f, 0,
                    std::max(1.0f, 2.0f * scale));
    }
  }
  const float radius = theme.corner_radius * scale;
  list->AddRectFilled(ImVec2(box.x0, box.y0), ImVec2(box.x1, box.y1), ToImColor(theme.box), radius);
  if ((theme.border & 0xFF) && theme.border_width > 0.0f) {
    const float bw = std::max(1.0f, std::round(theme.border_width * scale));
    list->AddRect(ImVec2(box.x0 + bw * 0.5f, box.y0 + bw * 0.5f),
                  ImVec2(box.x1 - bw * 0.5f, box.y1 - bw * 0.5f), ToImColor(theme.border), radius,
                  0, bw);
  }

  // Frame-time graph: the last frames, newest on the right; up to 2.5x the usual frame time, that
  // time marked, frames over twice it in the spike colour.
  auto draw_graph = [&](float gx0, float gy0, float gx1, float gy1) {
    const float h_max = gy1 - gy0;
    const float range = st.target_ms * 2.5f;
    const float unit = std::max(1.0f, std::round(scale));
    const size_t columns = size_t(std::max(1.0f, (gx1 - gx0) / unit));
    const size_t n = std::min(columns, st.history_count);
    const float col = (gx1 - gx0) / float(columns);
    std::vector<ImVec2> points;
    points.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t idx = (st.history_head + st.history.size() - n + i) % st.history.size();
      const float v = st.history[idx];
      const float h = std::min(v / range, 1.0f) * h_max;
      const float cx = gx1 - float(n - i) * col;
      list->AddRectFilled(ImVec2(cx, gy1 - h), ImVec2(cx + col, gy1),
                          v > st.target_ms * 2.0f ? ToImColor(theme.graph_spike)
                                                  : ToImColor(theme.graph_fill));
      points.emplace_back(cx + col * 0.5f, gy1 - h);
    }
    const float target_y = std::round(gy1 - h_max / 2.5f);
    list->AddLine(ImVec2(gx0, target_y), ImVec2(gx1, target_y), ToImColor(theme.graph_target),
                  std::max(1.0f, scale));
    if (points.size() >= 2) {
      list->AddPolyline(points.data(), int(points.size()), ToImColor(theme.graph_line), 0,
                        std::max(1.0f, 1.5f * scale));
    }
  };

  float x = box.x0 + pad_x, y = box.y0 + pad_y;
  if (layout == Layout::kBasic) {
    head_font.Draw(list, x, y, text_color, fps);
    head_font.Draw(list, x + head_font.Width(fps), y, label_color, fps_unit);
    return;
  }
  if (layout == Layout::kLine) {
    for (const Piece& piece : line_pieces) {
      x += piece.space;
      if (piece.graph) {
        draw_graph(x, y + small_size * 0.1f, x + line_graph_w, y + small_size * 0.9f);
        x += line_graph_w;
      } else {
        body_font.Draw(list, x, y, piece.label ? label_color : text_color, piece.text);
        x += body_font.Width(piece.text);
      }
    }
    return;
  }
  head_font.Draw(list, x, y, text_color, fps);
  head_font.Draw(list, x + head_font.Width(fps), y, label_color, fps_unit);
  const float ms_x = box.x1 - pad_x - head_font.Width(ms) - head_font.Width(ms_unit);
  head_font.Draw(list, ms_x, y, text_color, ms);
  head_font.Draw(list, ms_x + head_font.Width(ms), y, label_color, ms_unit);
  y += big_size + gap;
  draw_graph(box.x0 + pad_x, y, box.x1 - pad_x, y + graph_h);
  y += graph_h + gap;

  // CPU / GPU / memory table: names left, values right-aligned in their columns.
  for (size_t ri = 0; ri < rows.size(); ++ri) {
    const Row& r = rows[ri];
    float cx = box.x0 + pad_x;
    body_font.Draw(list, cx, y, label_color, r.cells[0]);
    cx += col_w[0];
    for (int c = 1; c < 4; ++c) {
      cx += col_gap;
      const bool label = ri == 2 && c == 2;  // "VRAM"
      const float w = body_font.Width(r.cells[c]);
      body_font.Draw(list, label ? cx : cx + col_w[c] - w, y, label ? label_color : text_color,
                     r.cells[c]);
      cx += col_w[c];
    }
    y += small_size + gap;
  }
}

void FpsOverlayDialog::DrawLegacy(ImGuiIO& io) {
  Presenter::GuestFrameStats stats;
  if (presenter_) {
    stats = presenter_->GetGuestFrameStats();
  }

  constexpr float kMargin = 10.0f;
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - kMargin, kMargin), ImGuiCond_Always,
                          ImVec2(1.0f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.4f);
  ImGui::PushFont(nullptr, 20.0f);
  if (ImGui::Begin("##fps_overlay", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoFocusOnAppearing |
                       ImGuiWindowFlags_AlwaysAutoResize)) {
    const int32_t detail = REXCVAR_GET(show_fps_counter_detail);
    if (stats.frame_count > 0 && stats.fps > 0.0 && detail <= 0) {
      ImGui::Text("%.0f FPS", stats.fps);
    } else if (stats.frame_count > 0 && stats.fps > 0.0 && detail == 1) {
      ImGui::Text("%.0f FPS", stats.fps);
      ImGui::PushFont(nullptr, 14.0f);
      ImGui::Text("%.2f ms", stats.frame_time_ms);
      ImGui::PopFont();
    } else if (stats.frame_count > 0 && stats.fps > 0.0) {
      ImGui::Text("%.0f FPS", stats.fps);
      ImGui::PushFont(nullptr, 14.0f);
      ImGui::Text("%.2f ms", stats.frame_time_ms);
      // Time the GPU emulation thread spent blocked on host GPU fences last
      // frame: near the frame time = GPU-bound, near zero = thread-bound.
      ImGui::Text("wait %.2f ms", stats.wait_ms);
      if (stats.gpu_ms > 0.0) {
        // Device-timeline span of a recent frame (first to last command,
        // including idle gaps between submissions).
        ImGui::Text("gpu %.2f ms", stats.gpu_ms);
        double gpu_known_ms = stats.gpu_draw_ms + stats.gpu_resolve_ms + stats.gpu_dump_ms;
        if (gpu_known_ms > 0.0) {
          // "other" covers everything not in a bucket: render target
          // ownership transfers, barriers, and idle gaps.
          ImGui::Text("draw %.2f  res %.2f", stats.gpu_draw_ms, stats.gpu_resolve_ms);
          ImGui::Text("dump %.2f  other %.2f", stats.gpu_dump_ms,
                      std::max(0.0, stats.gpu_ms - gpu_known_ms));
        }
      }
      ImGui::PopFont();
    } else {
      ImGui::TextUnformatted("-- FPS");
    }
  }
  ImGui::End();
  ImGui::PopFont();
}

}  // namespace rex::ui
