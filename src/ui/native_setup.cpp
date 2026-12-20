/**
 * @file        ui/native_setup.cpp
 * @brief       The native setup window (Windows) and its helpers. See rex/ui/native_setup.h.
 *
 * Drawn with Direct2D / DirectWrite in Windows 11 (Fluent) colours, sizes and type; no controls of
 * its own besides the system's file and folder pickers. One page at a time: the choices, the install
 * with one progress bar, done (Play) or failed.
 */

#include <rex/ui/native_setup.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/filesystem/devices/disc_image_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/system/xio.h>
#include <rex/system/xtypes.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#endif

REXCVAR_DEFINE_STRING(setup_shortcut_folder, "", "Setup",
                      "Tests: make the setup's shortcuts in this folder instead of the desktop and the "
                      "Start menu");
REXCVAR_DEFINE_STRING(setup_test_choices, "", "Setup",
                      "Tests: 'disc1|disc2|install folder': fill the setup page with these and press "
                      "Install; the window closes when it is done");
REXCVAR_DEFINE_STRING(setup_test_snap_dir, "", "Setup",
                      "Tests: save every page of the setup window as a PNG here (drawn by the window "
                      "itself)");
REXCVAR_DEFINE_STRING(setup_test_theme, "", "Setup",
                      "Tests: 'light' or 'dark' instead of the system's setting");
REXCVAR_DEFINE_BOOL(setup_test_play, false, "Setup",
                    "Tests: with setup_test_choices, press Play at the end instead of closing");

namespace rex::ui::setup {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------------------------
// Portable helpers
// ---------------------------------------------------------------------------------------------

std::string FormatBytes(uint64_t bytes) {
  const double gb = double(bytes) / (1024.0 * 1024.0 * 1024.0);
  if (gb >= 1.0) {
    return fmt::format("{:.2f} GB", gb);
  }
  return fmt::format("{:.0f} MB", std::max(1.0, double(bytes) / (1024.0 * 1024.0)));
}

uint64_t FreeSpace(const fs::path& path) {
  std::error_code ec;
  fs::path p = path;
  while (!p.empty() && !fs::exists(p, ec)) {
    const fs::path parent = p.parent_path();
    if (parent == p) {
      break;
    }
    p = parent;
  }
  if (p.empty()) {
    return 0;
  }
  const auto info = fs::space(p, ec);
  return ec ? 0 : info.available;
}

namespace {

struct ImageWalker {
  StepContext* ctx = nullptr;
  fs::path dest;
  uint64_t total = 0;
  uint64_t done = 0;
  std::vector<uint8_t> buffer;
  std::string error;

  bool Walk(rex::filesystem::Entry* dir, const fs::path& out) {
    for (const auto& child : dir->children()) {
      if (ctx && ctx->Cancelled()) {
        return false;
      }
      rex::filesystem::Entry* entry = child.get();
      const fs::path target = out / fs::u8path(entry->name());
      std::error_code ec;
      if (entry->attributes() & rex::system::X_FILE_ATTRIBUTE_DIRECTORY) {
        fs::create_directories(target, ec);
        if (ec) {
          error = fmt::format("Couldn't make the folder {}: {}", rex::path_to_utf8(target), ec.message());
          return false;
        }
        if (!Walk(entry, target)) {
          return false;
        }
        continue;
      }
      if (!Copy(entry, target)) {
        return false;
      }
    }
    return true;
  }

  bool Copy(rex::filesystem::Entry* entry, const fs::path& target) {
    std::error_code ec;
    const uint64_t size = entry->size();
    if (fs::is_regular_file(target, ec) && fs::file_size(target, ec) == size) {
      done += size;  // already there (a stopped install that resumes)
      Report(entry);
      return true;
    }
    rex::filesystem::File* file = nullptr;
    if (XFAILED(entry->Open(0x80000000 /* GENERIC_READ */, &file)) || !file) {
      error = fmt::format("Couldn't read {} from the disc image.", entry->path());
      return false;
    }
    const fs::path partial = fs::path(target).concat(".part");
    FILE* f = rex::filesystem::OpenFile(partial, "wb");
    if (!f) {
      file->Destroy();
      error = fmt::format("Couldn't write {}.", rex::path_to_utf8(target));
      return false;
    }
    bool ok = true;
    uint64_t offset = 0;
    while (offset < size) {
      if (ctx && ctx->Cancelled()) {
        ok = false;
        break;
      }
      const size_t chunk = size_t(std::min<uint64_t>(buffer.size(), size - offset));
      size_t read = 0;
      if (XFAILED(file->ReadSync(std::span<uint8_t>(buffer.data(), chunk), size_t(offset), &read)) ||
          read != chunk) {
        error = fmt::format("Couldn't read {} from the disc image.", entry->path());
        ok = false;
        break;
      }
      if (fwrite(buffer.data(), 1, chunk, f) != chunk) {
        error = fmt::format("Couldn't write {} (is the drive full?).", rex::path_to_utf8(target));
        ok = false;
        break;
      }
      offset += chunk;
      done += chunk;
      Report(entry);
    }
    file->Destroy();
    if (fclose(f) != 0 && ok) {
      error = fmt::format("Couldn't write {} (is the drive full?).", rex::path_to_utf8(target));
      ok = false;
    }
    if (!ok) {
      fs::remove(partial, ec);
      return false;
    }
    fs::remove(target, ec);
    fs::rename(partial, target, ec);
    if (ec) {
      error = fmt::format("Couldn't write {}: {}", rex::path_to_utf8(target), ec.message());
      return false;
    }
    return true;
  }

  void Report(rex::filesystem::Entry* entry) {
    if (ctx) {
      ctx->Progress(total ? double(done) / double(total) : 0.0);
      ctx->Detail(entry->path());
    }
  }
};

}  // namespace

uint64_t DiscImageBytes(const fs::path& image) {
  rex::filesystem::DiscImageDevice device("\\Device\\SetupSize", image);
  return device.Initialize() ? device.total_file_size() : 0;
}

std::string ExtractDiscImage(const fs::path& image, const fs::path& dest, StepContext& ctx) {
  rex::filesystem::DiscImageDevice device("\\Device\\SetupExtract", image);
  if (!device.Initialize() || !device.root()) {
    return fmt::format("Couldn't open the disc image {}.", rex::path_to_utf8(image.filename()));
  }
  std::error_code ec;
  fs::create_directories(dest, ec);
  if (ec) {
    return fmt::format("Couldn't make the folder {}: {}", rex::path_to_utf8(dest), ec.message());
  }
  ImageWalker walker;
  walker.ctx = &ctx;
  walker.total = device.total_file_size();
  walker.buffer.resize(8 * 1024 * 1024);
  auto* root = const_cast<rex::filesystem::Entry*>(device.root());
  if (!walker.Walk(root, dest)) {
    return walker.error.empty() ? std::string("Stopped.") : walker.error;
  }
  REXLOG_INFO("Setup: extracted {} ({} files' bytes: {}) to {}", rex::path_to_utf8(image.filename()),
              device.file_count(), walker.total, rex::path_to_utf8(dest));
  return {};
}

namespace {

std::string Lower(std::string s) {
  for (auto& c : s) {
    c = char(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

bool Skipped(const std::string& name, const std::vector<std::string>& skip) {
  const std::string lower = Lower(name);
  for (const auto& pattern : skip) {
    const std::string p = Lower(pattern);
    if (p.size() > 1 && p[0] == '*') {
      const std::string ext = p.substr(1);
      if (lower.size() >= ext.size() && lower.compare(lower.size() - ext.size(), ext.size(), ext) == 0) {
        return true;
      }
    } else if (lower == p) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::string CopyFolder(const fs::path& from, const fs::path& to, const std::vector<std::string>& dirs,
                       const std::vector<std::string>& skip, StepContext& ctx) {
  std::error_code ec;
  if (fs::equivalent(from, to, ec)) {
    return {};  // installing where it already is
  }
  struct Item {
    fs::path src, dst;
    uint64_t size;
  };
  std::vector<Item> items;
  uint64_t total = 0;
  for (const auto& entry : fs::directory_iterator(from, ec)) {
    const std::string name = rex::path_to_utf8(entry.path().filename());
    if (Skipped(name, skip)) {
      continue;
    }
    if (entry.is_regular_file(ec)) {
      items.push_back({entry.path(), to / entry.path().filename(), entry.file_size(ec)});
      total += items.back().size;
    } else if (entry.is_directory(ec) &&
               std::any_of(dirs.begin(), dirs.end(),
                           [&](const std::string& d) { return d == "*" || Lower(d) == Lower(name); })) {
      for (const auto& sub : fs::recursive_directory_iterator(entry.path(), ec)) {
        if (sub.is_regular_file(ec)) {
          items.push_back({sub.path(), to / fs::relative(sub.path(), from, ec), sub.file_size(ec)});
          total += items.back().size;
        }
      }
    }
  }
  uint64_t done = 0;
  for (const auto& item : items) {
    if (ctx.Cancelled()) {
      return "Stopped.";
    }
    ctx.Detail(rex::path_to_utf8(item.dst.filename()));
    std::error_code size_ec;
    if (fs::file_size(item.dst, size_ec) == item.size && !size_ec) {
      done += item.size;  // already there (a stopped install resumes)
      ctx.Progress(total ? double(done) / double(total) : 1.0);
      continue;
    }
    fs::create_directories(item.dst.parent_path(), ec);
    fs::copy_file(item.src, item.dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
      return fmt::format("Couldn't copy {}: {}", rex::path_to_utf8(item.src.filename()), ec.message());
    }
    done += item.size;
    ctx.Progress(total ? double(done) / double(total) : 1.0);
  }
  return {};
}

// ---- Icon ----

namespace {

// Lanczos-3 resize of a premultiplied RGBA float image (square to square).
std::vector<float> Resize(const std::vector<float>& src, int s, int n) {
  auto lanczos = [](double x) {
    x = std::abs(x);
    if (x < 1e-8) {
      return 1.0;
    }
    if (x >= 3.0) {
      return 0.0;
    }
    const double pi = 3.14159265358979323846;
    return 3.0 * std::sin(pi * x) * std::sin(pi * x / 3.0) / (pi * pi * x * x);
  };
  const double scale = double(s) / double(n);
  const double support = 3.0 * std::max(1.0, scale);
  const double fscale = std::max(1.0, scale);
  struct Tap {
    int first;
    std::vector<double> w;
  };
  std::vector<Tap> taps(n);
  for (int i = 0; i < n; ++i) {
    const double center = (i + 0.5) * scale;
    const int first = std::max(0, int(std::floor(center - support)));
    const int last = std::min(s - 1, int(std::ceil(center + support)));
    double sum = 0;
    taps[i].first = first;
    for (int j = first; j <= last; ++j) {
      const double w = lanczos((j + 0.5 - center) / fscale);
      taps[i].w.push_back(w);
      sum += w;
    }
    for (auto& w : taps[i].w) {
      w = sum != 0 ? w / sum : 0;
    }
  }
  std::vector<float> rows(size_t(n) * s * 4);  // horizontal pass: s rows, n columns
  for (int y = 0; y < s; ++y) {
    for (int x = 0; x < n; ++x) {
      double acc[4] = {};
      const auto& t = taps[x];
      for (size_t k = 0; k < t.w.size(); ++k) {
        const float* p = &src[(size_t(y) * s + t.first + k) * 4];
        for (int c = 0; c < 4; ++c) {
          acc[c] += p[c] * t.w[k];
        }
      }
      for (int c = 0; c < 4; ++c) {
        rows[(size_t(y) * n + x) * 4 + c] = float(acc[c]);
      }
    }
  }
  std::vector<float> out(size_t(n) * n * 4);
  for (int y = 0; y < n; ++y) {
    const auto& t = taps[y];
    for (int x = 0; x < n; ++x) {
      double acc[4] = {};
      for (size_t k = 0; k < t.w.size(); ++k) {
        const float* p = &rows[((t.first + k) * n + x) * 4];
        for (int c = 0; c < 4; ++c) {
          acc[c] += p[c] * t.w[k];
        }
      }
      for (int c = 0; c < 4; ++c) {
        out[(size_t(y) * n + x) * 4 + c] = float(acc[c]);
      }
    }
  }
  return out;
}

}  // namespace

bool WriteIcon(const std::vector<uint8_t>& rgba, int width, int height, const fs::path& ico) {
  if (width <= 0 || height <= 0 || rgba.size() < size_t(width) * height * 4) {
    return false;
  }
  // Visible pixels' bounds.
  int x0 = width, y0 = height, x1 = -1, y1 = -1;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      if (rgba[(size_t(y) * width + x) * 4 + 3]) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
      }
    }
  }
  if (x1 < 0) {
    return false;
  }
  const int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
  const int side = std::max(cw, ch);
  std::vector<float> square(size_t(side) * side * 4, 0.0f);  // premultiplied
  const int ox = (side - cw) / 2, oy = (side - ch) / 2;
  for (int y = 0; y < ch; ++y) {
    for (int x = 0; x < cw; ++x) {
      const uint8_t* p = &rgba[(size_t(y0 + y) * width + x0 + x) * 4];
      float* q = &square[(size_t(oy + y) * side + ox + x) * 4];
      const float a = p[3] / 255.0f;
      q[0] = p[0] / 255.0f * a;
      q[1] = p[1] / 255.0f * a;
      q[2] = p[2] / 255.0f * a;
      q[3] = a;
    }
  }
  static constexpr int kSizes[] = {256, 128, 64, 48, 32, 24, 16};
  std::vector<std::vector<uint8_t>> blobs;
  for (int s : kSizes) {
    // A little transparent margin, none at 32 px and below where every pixel counts.
    const int inner = s <= 32 ? s : int(std::lround(s * (1.0 - 2.0 / 32.0)));
    const std::vector<float> img = Resize(square, side, inner);
    const int off = (s - inner) / 2;
    std::vector<uint8_t> bgra(size_t(s) * s * 4, 0);  // bottom-up rows
    for (int y = 0; y < inner; ++y) {
      for (int x = 0; x < inner; ++x) {
        const float* p = &img[(size_t(y) * inner + x) * 4];
        const float a = std::clamp(p[3], 0.0f, 1.0f);
        uint8_t* q = &bgra[(size_t(s - 1 - (off + y)) * s + off + x) * 4];
        auto chan = [&](float v) {
          return uint8_t(std::lround(std::clamp(a > 0 ? v / a : 0.0f, 0.0f, 1.0f) * 255.0f));
        };
        q[0] = chan(p[2]);
        q[1] = chan(p[1]);
        q[2] = chan(p[0]);
        q[3] = uint8_t(std::lround(a * 255.0f));
      }
    }
    const uint32_t mask_stride = ((s + 31) / 32) * 4;
    std::vector<uint8_t> blob(40);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&blob[at], &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(&blob[at], &v, 2); };
    put32(0, 40);
    put32(4, uint32_t(s));
    put32(8, uint32_t(s * 2));
    put16(12, 1);
    put16(14, 32);
    put32(20, uint32_t(bgra.size() + mask_stride * s));
    blob.insert(blob.end(), bgra.begin(), bgra.end());
    blob.resize(blob.size() + size_t(mask_stride) * s, 0);  // alpha decides
    blobs.push_back(std::move(blob));
  }
  std::vector<uint8_t> file(6 + 16 * blobs.size());
  auto put16f = [&](size_t at, uint16_t v) { std::memcpy(&file[at], &v, 2); };
  auto put32f = [&](size_t at, uint32_t v) { std::memcpy(&file[at], &v, 4); };
  put16f(2, 1);
  put16f(4, uint16_t(blobs.size()));
  uint32_t offset = uint32_t(file.size());
  for (size_t i = 0; i < blobs.size(); ++i) {
    const size_t e = 6 + 16 * i;
    file[e] = uint8_t(kSizes[i] % 256);
    file[e + 1] = uint8_t(kSizes[i] % 256);
    put16f(e + 4, 1);
    put16f(e + 6, 32);
    put32f(e + 8, uint32_t(blobs[i].size()));
    put32f(e + 12, offset);
    offset += uint32_t(blobs[i].size());
  }
  for (const auto& b : blobs) {
    file.insert(file.end(), b.begin(), b.end());
  }
  std::error_code ec;
  fs::create_directories(ico.parent_path(), ec);
  const fs::path partial = fs::path(ico).concat(".part");
  FILE* f = rex::filesystem::OpenFile(partial, "wb");
  if (!f) {
    return false;
  }
  const bool ok = fwrite(file.data(), 1, file.size(), f) == file.size();
  if (fclose(f) != 0 || !ok) {
    fs::remove(partial, ec);
    return false;
  }
  fs::remove(ico, ec);
  fs::rename(partial, ico, ec);
  return !ec;
}

#if !REX_PLATFORM_WIN32

std::string GpuFingerprint() {
  return {};
}

Outcome Run(const Options&, Choices*) {
  return Outcome::kUnavailable;
}
std::string RunProgram(const fs::path&, const std::vector<std::string>&, const fs::path&, StepContext&,
                       const std::function<void()>&) {
  return "Not available on this system.";
}
std::string MakeShortcut(const fs::path&, const fs::path&, const fs::path&, const std::string&) {
  return {};
}
fs::path DesktopFolder() {
  return {};
}
fs::path StartMenuFolder() {
  return {};
}
void ApplyWindowIcon(void*, const fs::path&) {}

#else  // REX_PLATFORM_WIN32

using Microsoft::WRL::ComPtr;

namespace {

std::wstring Wide(std::string_view s) {
  if (s.empty()) {
    return {};
  }
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}

fs::path KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR raw = nullptr;
  fs::path p;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &raw)) && raw) {
    p = raw;
  }
  CoTaskMemFree(raw);
  return p;
}

std::wstring QuoteArg(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) {
    return a;
  }
  std::wstring out = L"\"";
  size_t slashes = 0;
  for (wchar_t c : a) {
    if (c == L'\\') {
      ++slashes;
      continue;
    }
    if (c == L'"') {
      out.append(slashes * 2 + 1, L'\\');
    } else {
      out.append(slashes, L'\\');
    }
    slashes = 0;
    out += c;
  }
  out.append(slashes * 2, L'\\');
  out += L'"';
  return out;
}

}  // namespace

fs::path DesktopFolder() {
  const std::string test = REXCVAR_GET(setup_shortcut_folder);
  return test.empty() ? KnownFolder(FOLDERID_Desktop) : fs::u8path(test) / "Desktop";
}

fs::path StartMenuFolder() {
  const std::string test = REXCVAR_GET(setup_shortcut_folder);
  return test.empty() ? KnownFolder(FOLDERID_Programs) : fs::u8path(test) / "Start Menu";
}

std::string MakeShortcut(const fs::path& lnk, const fs::path& target, const fs::path& icon,
                         const std::string& description) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  std::string error;
  {
    ComPtr<IShellLinkW> link;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (SUCCEEDED(hr)) {
      link->SetPath(target.c_str());
      link->SetWorkingDirectory(target.parent_path().c_str());
      link->SetDescription(Wide(description).c_str());
      if (!icon.empty()) {
        link->SetIconLocation(icon.c_str(), 0);
      }
      ComPtr<IPersistFile> file;
      hr = link.As(&file);
      if (SUCCEEDED(hr)) {
        std::error_code ec;
        fs::create_directories(lnk.parent_path(), ec);
        hr = file->Save(lnk.c_str(), TRUE);
      }
    }
    if (FAILED(hr)) {
      error = fmt::format("Couldn't make the shortcut {} (error {:08X}).", rex::path_to_utf8(lnk),
                          uint32_t(hr));
    }
  }
  if (SUCCEEDED(init)) {
    CoUninitialize();
  }
  return error;
}

void ApplyWindowIcon(void* native_window, const fs::path& ico) {
  HWND hwnd = static_cast<HWND>(native_window);
  std::error_code ec;
  if (!hwnd || !fs::is_regular_file(ico, ec)) {
    return;
  }
  const UINT dpi = GetDpiForWindow(hwnd);
  const int size_big = GetSystemMetricsForDpi(SM_CXICON, dpi);
  const int size_small = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
  // Kept for the life of the process (the window may use them until it ends).
  if (HICON icon_big = static_cast<HICON>(
          LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, size_big, size_big, LR_LOADFROMFILE))) {
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon_big));
  }
  if (HICON icon_small = static_cast<HICON>(
          LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, size_small, size_small, LR_LOADFROMFILE))) {
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon_small));
  }
}

std::string RunProgram(const fs::path& exe, const std::vector<std::string>& args, const fs::path& work_dir,
                       StepContext& ctx, const std::function<void()>& on_poll) {
  std::wstring cmd = QuoteArg(exe.wstring());
  for (const auto& a : args) {
    cmd += L' ';
    cmd += QuoteArg(Wide(a));
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      work_dir.empty() ? nullptr : work_dir.c_str(), &si, &pi)) {
    return fmt::format("Couldn't start {} (error {}).", rex::path_to_utf8(exe.filename()), GetLastError());
  }
  REXLOG_INFO("Setup: started {} (pid {})", rex::path_to_utf8(exe), pi.dwProcessId);
  std::string error;
  for (;;) {
    const DWORD wait = WaitForSingleObject(pi.hProcess, 100);
    if (on_poll) {
      on_poll();
    }
    if (wait == WAIT_OBJECT_0) {
      DWORD code = 1;
      GetExitCodeProcess(pi.hProcess, &code);
      if (code != 0) {
        error = fmt::format("{} ended with code {} (see the logs folder).", rex::path_to_utf8(exe.filename()),
                            code);
      }
      break;
    }
    if (ctx.Cancelled()) {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 10000);
      error = "Stopped.";
      break;
    }
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return error;
}

std::string GpuFingerprint() {
  HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
  if (!loader) {
    return {};
  }
  std::string line;
  auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
  auto create = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance")) : nullptr;
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo = &app;
  VkInstance instance = VK_NULL_HANDLE;
  if (create && create(&info, nullptr, &instance) == VK_SUCCESS) {
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
    auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
    uint32_t count = 0;
    std::vector<VkPhysicalDevice> devices;
    if (enumerate && props && enumerate(instance, &count, nullptr) == VK_SUCCESS && count) {
      devices.resize(count);
      enumerate(instance, &count, devices.data());
      devices.resize(count);
    }
    // As VulkanProvider: the vulkan_device index when set, else discrete before integrated before the
    // rest, in enumeration order (the feature bits it also weighs are on every GPU this port runs on).
    int chosen = -1;
    const std::string forced = rex::cvar::GetFlagByName("vulkan_device");
    const int index = forced.empty() ? -1 : std::atoi(forced.c_str());
    if (index >= 0 && size_t(index) < devices.size()) {
      chosen = index;
    } else {
      int best = -1;
      for (size_t i = 0; i < devices.size(); ++i) {
        VkPhysicalDeviceProperties p;
        props(devices[i], &p);
        const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 2
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1
                                                                                   : 0;
        if (score > best) {
          best = score;
          chosen = int(i);
        }
      }
    }
    if (chosen >= 0) {
      VkPhysicalDeviceProperties p;
      props(devices[size_t(chosen)], &p);
      std::string uuid;
      for (uint8_t b : p.pipelineCacheUUID) {
        uuid += fmt::format("{:02x}", b);
      }
      line = fmt::format("vendor {:04x} device {:04x} driver {:08x} cache {} {}", p.vendorID, p.deviceID,
                         p.driverVersion, uuid, p.deviceName);
    }
    if (destroy) {
      destroy(instance, nullptr);
    }
  }
  FreeLibrary(loader);
  return line;
}

// ---------------------------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------------------------

namespace {

D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.0f) {
  return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a);
}

D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
  return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0f);
}

struct Theme {
  bool dark = false;
  D2D1_COLOR_F bg, card, card_stroke, text, text2, text_off, button, button_hover, button_pressed,
      button_stroke, accent, accent_hover, accent_pressed, accent_text, accent_off, success, error,
      caution, track;
};

bool SystemDark() {
  DWORD value = 1, size = sizeof(value);
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
    return false;
  }
  return value == 0;
}

// The accent palette Windows shows (Settings > Personalization > Colors): 8 RGBA entries, light 3
// to dark 3. Fluent's accent buttons use "dark 1" on light and "light 2" on dark.
bool AccentColor(bool dark, uint32_t* rgb) {
  uint8_t palette[32];
  DWORD size = sizeof(palette);
  if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                   L"AccentPalette", RRF_RT_REG_BINARY, nullptr, palette, &size) != ERROR_SUCCESS ||
      size < 32) {
    return false;
  }
  const uint8_t* c = &palette[(dark ? 1 : 4) * 4];
  *rgb = uint32_t(c[0]) << 16 | uint32_t(c[1]) << 8 | c[2];
  return true;
}

Theme MakeTheme(bool dark) {
  Theme t;
  t.dark = dark;
  uint32_t accent = dark ? 0x60CDFF : 0x005FB8;  // Windows 11's default blue
  AccentColor(dark, &accent);
  t.accent = Rgb(accent);
  if (dark) {
    t.bg = Rgb(0x202020);
    t.card = Rgb(0x2B2B2B);
    t.card_stroke = Rgb(0x1D1D1D);
    t.text = Rgb(0xFFFFFF);
    t.text2 = Rgb(0xC5C5C5);
    t.text_off = Rgb(0x787878);
    t.button = Rgb(0x2D2D2D);
    t.button_hover = Rgb(0x323232);
    t.button_pressed = Rgb(0x272727);
    t.button_stroke = Rgb(0x3A3A3A);
    t.accent_hover = Mix(t.accent, Rgb(0x202020), 0.10f);
    t.accent_pressed = Mix(t.accent, Rgb(0x202020), 0.20f);
    t.accent_text = Rgb(0x000000);
    t.accent_off = Rgb(0x434343);
    t.success = Rgb(0x6CCB5F);
    t.error = Rgb(0xFF99A4);
    t.caution = Rgb(0xFCE100);
    t.track = Rgb(0x3F3F3F);
  } else {
    t.bg = Rgb(0xF3F3F3);
    t.card = Rgb(0xFBFBFB);
    t.card_stroke = Rgb(0xE5E5E5);
    t.text = Rgb(0x1B1B1B);
    t.text2 = Rgb(0x5D5D5D);
    t.text_off = Rgb(0xA0A0A0);
    t.button = Rgb(0xFDFDFD);
    t.button_hover = Rgb(0xF6F6F6);
    t.button_pressed = Rgb(0xF0F0F0);
    t.button_stroke = Rgb(0xD9D9D9);
    t.accent_hover = Mix(t.accent, Rgb(0xF3F3F3), 0.10f);
    t.accent_pressed = Mix(t.accent, Rgb(0xF3F3F3), 0.20f);
    t.accent_text = Rgb(0xFFFFFF);
    t.accent_off = Rgb(0xBFBFBF);
    t.success = Rgb(0x0F7B0F);
    t.error = Rgb(0xC42B1C);
    t.caution = Rgb(0x9D5D00);
    t.track = Rgb(0xDCDCDC);
  }
  return t;
}

enum class Page { kChoose, kInstalling, kDone, kFailed };

enum Hot : int {
  kNone = 0,
  kBrowse = 100,  // + slot
  kBrowseFolder = 150,  // + slot
  kChangeDir = 200,
  kToggleDesktop = 210,
  kToggleStartMenu = 211,
  kPrimary = 300,
  kSecondary = 301,
};

constexpr float kWidth = 600.0f;
constexpr float kMargin = 24.0f;
constexpr float kPad = 16.0f;
constexpr float kButtonW = 104.0f;
constexpr float kButtonH = 32.0f;
constexpr UINT kTimerId = 1;
constexpr UINT kMsgFinished = WM_APP + 1;

class SetupWindow : public StepContext {
 public:
  SetupWindow(const Options& options) : options_(options) {}

  Outcome Run(Choices* chosen);

  // StepContext (install thread).
  void Progress(double fraction) override {
    std::lock_guard<std::mutex> lock(mutex_);
    step_fraction_ = std::clamp(fraction, 0.0, 1.0);
  }
  void Detail(std::string text) override {
    std::lock_guard<std::mutex> lock(mutex_);
    detail_ = std::move(text);
  }
  bool Cancelled() const override { return cancel_.load(); }

 private:
  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);

  bool CreateDeviceResources();
  void CreateFormats();
  float Draw(ID2D1RenderTarget* rt, bool measure);  // returns the content height (DIPs)
  void Paint();
  void FitWindow();
  void Snap(const std::string& name);
  void OnClick(int id);
  void PickDisc(size_t slot, bool folder = false);
  void TakeArt(const std::vector<uint8_t>& bytes);
  void ApplyArt();
  void PickFolder();
  void CheckSlot(size_t slot);
  void UpdateSpace();
  bool CanInstall() const;
  void StartInstall();
  void InstallThread();
  bool ConfirmStop();
  void SetPage(Page page);
  void Close(Outcome outcome);

  // Drawing helpers (measure = layout only).
  float Text(ID2D1RenderTarget* rt, bool measure, const std::string& text, IDWriteTextFormat* format,
             float x, float y, float w, D2D1_COLOR_F color, bool single_line = false,
             bool center = false, float h = 0);
  void Button(ID2D1RenderTarget* rt, bool measure, int id, D2D1_RECT_F r, const std::string& text,
              bool accent, bool enabled);
  void Toggle(ID2D1RenderTarget* rt, bool measure, int id, float x, float y, bool on);
  void Card(ID2D1RenderTarget* rt, bool measure, float y, float h);
  float Status(ID2D1RenderTarget* rt, bool measure, float x, float y, float w, bool ok, bool warn,
               const std::string& message);

  const Options& options_;
  Theme theme_;
  HWND hwnd_ = nullptr;
  UINT dpi_ = 96;
  float content_h_ = 480.0f;
  Outcome outcome_ = Outcome::kClosed;
  bool test_ = false;

  ComPtr<ID2D1Factory> d2d_;
  ComPtr<IDWriteFactory> dwrite_;
  ComPtr<ID2D1HwndRenderTarget> target_;
  ComPtr<ID2D1SolidColorBrush> brush_;  // of target_
  ID2D1SolidColorBrush* draw_brush_ = nullptr;  // of the target being drawn
  ComPtr<IDWriteTextFormat> f_title_, f_body_, f_strong_, f_small_, f_glyph_, f_button_;
  ComPtr<IDWriteInlineObject> ellipsis_;
  // The game's picture (Options::disc_art / art): PNG bytes, decoded once the window exists.
  std::vector<uint8_t> art_bytes_;
  ComPtr<IWICBitmap> art_;
  HICON art_icon_big_ = nullptr, art_icon_small_ = nullptr;

  struct HotRect {
    int id;
    D2D1_RECT_F r;
    bool enabled;
  };
  std::vector<HotRect> hot_;
  // Cards (top, height) from the last measuring pass: drawn first, under the contents.
  std::vector<std::pair<float, float>> cards_, cards_now_;
  int hover_ = kNone;
  int pressed_ = kNone;

  Page page_ = Page::kChoose;
  Choices choices_;
  std::vector<DiscCheck> checks_;
  std::vector<bool> checked_;
  uint64_t needed_ = 0, free_ = 0;
  int snap_count_ = 0;

  std::thread worker_;
  std::atomic<bool> cancel_{false};
  std::mutex mutex_;
  std::vector<Step> steps_;
  size_t step_index_ = 0;
  double step_fraction_ = 0;
  std::string detail_;
  std::string error_;
  bool finished_ = false;
  size_t snapped_step_ = size_t(-1);
};

float SetupWindow::Text(ID2D1RenderTarget* rt, bool measure, const std::string& text,
                        IDWriteTextFormat* format, float x, float y, float w, D2D1_COLOR_F color,
                        bool single_line, bool center, float h) {
  const std::wstring wide = Wide(text);
  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(dwrite_->CreateTextLayout(wide.c_str(), UINT32(wide.size()), format, std::max(w, 1.0f),
                                       h > 0 ? h : 10000.0f, &layout))) {
    return 0;
  }
  layout->SetWordWrapping(single_line ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP);
  if (single_line && ellipsis_) {
    // Paths keep their end (the file name) and lose their middle.
    DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, L'\\', 1};
    layout->SetTrimming(&trimming, ellipsis_.Get());
  }
  if (center) {
    layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  if (!measure && draw_brush_) {
    draw_brush_->SetColor(color);
    rt->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), draw_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }
  return metrics.height;
}

void SetupWindow::Button(ID2D1RenderTarget* rt, bool measure, int id, D2D1_RECT_F r, const std::string& text,
                         bool accent, bool enabled) {
  hot_.push_back({id, r, enabled});
  if (measure) {
    return;
  }
  const bool hover = enabled && hover_ == id;
  const bool pressed = hover && pressed_ == id;
  D2D1_COLOR_F fill, fg;
  if (accent) {
    fill = !enabled ? theme_.accent_off : pressed ? theme_.accent_pressed : hover ? theme_.accent_hover : theme_.accent;
    fg = enabled ? theme_.accent_text : (theme_.dark ? Rgb(0xA7A7A7) : Rgb(0xFFFFFF));
  } else {
    fill = pressed ? theme_.button_pressed : hover ? theme_.button_hover : theme_.button;
    fg = !enabled ? theme_.text_off : pressed ? theme_.text2 : theme_.text;
  }
  const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 4.0f, 4.0f);
  draw_brush_->SetColor(fill);
  rt->FillRoundedRectangle(rr, draw_brush_);
  if (!accent) {
    draw_brush_->SetColor(theme_.button_stroke);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f,
                                                           r.bottom - 0.5f),
                                               4.0f, 4.0f),
                             draw_brush_, 1.0f);
  }
  Text(rt, false, text, f_button_.Get(), r.left, r.top, r.right - r.left, fg, true, true,
       r.bottom - r.top);
}

void SetupWindow::Toggle(ID2D1RenderTarget* rt, bool measure, int id, float x, float y, bool on) {
  const D2D1_RECT_F r = D2D1::RectF(x, y, x + 40.0f, y + 20.0f);
  hot_.push_back({id, D2D1::RectF(r.left - 60.0f, r.top - 6.0f, r.right + 4.0f, r.bottom + 6.0f), true});
  if (measure) {
    return;
  }
  const bool hover = hover_ == id;
  // "On" / "Off" to its left, as Windows' toggle switches.
  Text(rt, false, on ? "On" : "Off", f_body_.Get(), x - 44.0f, y, 36.0f, theme_.text, true, false, 20.0f);
  const D2D1_ROUNDED_RECT track = D2D1::RoundedRect(r, 10.0f, 10.0f);
  const float knob = hover ? 7.0f : 6.0f;
  if (on) {
    draw_brush_->SetColor(hover ? theme_.accent_hover : theme_.accent);
    rt->FillRoundedRectangle(track, draw_brush_);
    draw_brush_->SetColor(theme_.accent_text);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.right - 10.0f, y + 10.0f), knob, knob), draw_brush_);
  } else {
    draw_brush_->SetColor(theme_.text2);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f,
                                                           r.bottom - 0.5f),
                                               9.5f, 9.5f),
                             draw_brush_, 1.0f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 10.0f, y + 10.0f), knob, knob), draw_brush_);
  }
}

void SetupWindow::Card(ID2D1RenderTarget* rt, bool measure, float y, float h) {
  if (measure) {
    return;
  }
  const D2D1_RECT_F r = D2D1::RectF(kMargin + 0.5f, y + 0.5f, kWidth - kMargin - 0.5f, y + h - 0.5f);
  draw_brush_->SetColor(theme_.card);
  rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), draw_brush_);
  draw_brush_->SetColor(theme_.card_stroke);
  rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), draw_brush_, 1.0f);
}

float SetupWindow::Status(ID2D1RenderTarget* rt, bool measure, float x, float y, float w, bool ok, bool warn,
                          const std::string& message) {
  // Segoe Fluent Icons: CompletedSolid, ErrorBadge, Warning.
  const wchar_t* glyph = ok && !warn ? L"\xEC61" : ok ? L"\xE7BA" : L"\xEA39";
  const D2D1_COLOR_F color = ok && !warn ? theme_.success : ok ? theme_.caution : theme_.error;
  if (!measure) {
    draw_brush_->SetColor(color);
    rt->DrawText(glyph, 1, f_glyph_.Get(), D2D1::RectF(x, y + 1.0f, x + 20.0f, y + 21.0f), draw_brush_);
  }
  const float h = Text(rt, measure, message, f_small_.Get(), x + 24.0f, y + 1.0f, w - 24.0f, theme_.text);
  return std::max(h + 1.0f, 18.0f);
}

void SetupWindow::CreateFormats() {
  ComPtr<IDWriteFontCollection> fonts;
  dwrite_->GetSystemFontCollection(&fonts);
  auto has = [&](const wchar_t* name) {
    UINT32 index = 0;
    BOOL exists = FALSE;
    return fonts && SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists;
  };
  const wchar_t* display = has(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
  const wchar_t* text = has(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
  const wchar_t* icons = has(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
  auto make = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>* out) {
    dwrite_->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                              size, L"en-us", out->ReleaseAndGetAddressOf());
  };
  make(display, 28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &f_title_);
  make(text, 14.0f, DWRITE_FONT_WEIGHT_NORMAL, &f_body_);
  make(text, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &f_strong_);
  make(text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, &f_small_);
  make(text, 14.0f, DWRITE_FONT_WEIGHT_NORMAL, &f_button_);
  make(icons, 16.0f, DWRITE_FONT_WEIGHT_NORMAL, &f_glyph_);
  dwrite_->CreateEllipsisTrimmingSign(f_small_.Get(), &ellipsis_);
}

float SetupWindow::Draw(ID2D1RenderTarget* rt, bool measure) {
  hot_.clear();
  cards_now_.clear();
  if (!measure) {
    rt->Clear(theme_.bg);
    for (const auto& [top, height] : cards_) {
      Card(rt, false, top, height);
    }
  }
  const float x0 = kMargin + kPad;
  const float inner_w = kWidth - 2 * (kMargin + kPad);
  float y = kMargin - 4.0f;
  // The game's picture left of its name, once known.
  const float art_size = 56.0f;
  const float head_x = art_ ? kMargin + art_size + 14.0f : kMargin;
  const float head_top = y;
  if (art_ && !measure) {
    ComPtr<ID2D1Bitmap> bitmap;
    if (SUCCEEDED(rt->CreateBitmapFromWicBitmap(art_.Get(), nullptr, &bitmap))) {
      rt->DrawBitmap(bitmap.Get(), D2D1::RectF(kMargin, y + 4.0f, kMargin + art_size, y + 4.0f + art_size), 1.0f,
                     D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
  }
  y += Text(rt, measure, options_.game_name, f_title_.Get(), head_x, y, kWidth - kMargin - head_x, theme_.text);
  y += 2.0f;
  std::string intro = options_.intro;
  if (page_ == Page::kInstalling && !options_.run_at_once) {
    intro = "Installing. This takes a few minutes.";
  }
  if (!intro.empty()) {
    y += Text(rt, measure, intro, f_body_.Get(), head_x, y, kWidth - kMargin - head_x, theme_.text2);
  }
  if (art_) {
    y = std::max(y, head_top + 4.0f + art_size);
  }
  y += 18.0f;

  if (page_ == Page::kChoose) {
    for (size_t i = 0; i < options_.discs.size(); ++i) {
      const DiscSlot& slot = options_.discs[i];
      const float top = y;
      float cy = y + 14.0f;
      const float text_w = inner_w - kButtonW - 12.0f;
      Text(rt, measure, slot.label + (slot.optional ? "  (optional)" : ""), f_body_.Get(), x0, cy, text_w,
           theme_.text, true);
      Button(rt, measure, kBrowse + int(i),
             D2D1::RectF(kWidth - kMargin - kPad - kButtonW, cy + 2.0f, kWidth - kMargin - kPad, cy + 2.0f + kButtonH),
             "Browse...", false, true);
      float row_text_w = text_w;
      if (slot.folder_ok) {
        const float right = kWidth - kMargin - kPad - kButtonW - 8.0f;
        Button(rt, measure, kBrowseFolder + int(i), D2D1::RectF(right - kButtonW, cy + 2.0f, right, cy + 2.0f + kButtonH),
               "Folder...", false, true);
        row_text_w -= kButtonW + 8.0f;
      }
      const fs::path& path = choices_.discs[i];
      Text(rt, measure,
           path.empty() ? std::string(slot.folder_ok ? "No disc image or game folder selected" : "No disc image selected")
                        : rex::path_to_utf8(path),
           f_small_.Get(), x0, cy + 21.0f, row_text_w, theme_.text2, true);
      cy += 44.0f;
      if (!path.empty() && checked_[i]) {
        cy += 6.0f;
        cy += Status(rt, measure, x0, cy, inner_w, checks_[i].ok, checks_[i].warn, checks_[i].message);
      }
      if ((path.empty() || !checks_[i].ok || checks_[i].warn) && !slot.recommended.empty()) {
        cy += 8.0f;
        std::string rec = "Recommended: " + slot.recommended;
        if (slot.recommended_size) {
          rec += " (" + FormatBytes(slot.recommended_size) + ")";
        }
        rec += ". Any dump of this same version works.";
        cy += Text(rt, measure, rec, f_small_.Get(), x0, cy, inner_w, theme_.text2);
        if (!slot.recommended_sha1.empty()) {
          cy += Text(rt, measure, "SHA-1 " + slot.recommended_sha1, f_small_.Get(), x0, cy, inner_w,
                     theme_.text2);
        }
      }
      if (slot.optional && path.empty() && !slot.missing_note.empty()) {
        cy += 4.0f;
        cy += Text(rt, measure, slot.missing_note, f_small_.Get(), x0, cy, inner_w, theme_.text2);
      }
      cy += 14.0f;
      cards_now_.push_back({top, cy - top});
      y = cy + 6.0f;
    }
    {
      const float top = y;
      float cy = y + 14.0f;
      const float text_w = inner_w - kButtonW - 12.0f;
      Text(rt, measure, options_.in_place ? "Installs here" : "Install location", f_body_.Get(), x0, cy, text_w,
           theme_.text, true);
      if (!options_.in_place) {
        Button(rt, measure, kChangeDir,
               D2D1::RectF(kWidth - kMargin - kPad - kButtonW, cy + 2.0f, kWidth - kMargin - kPad,
                           cy + 2.0f + kButtonH),
               "Change...", false, true);
      }
      Text(rt, measure, rex::path_to_utf8(choices_.install_dir), f_small_.Get(), x0, cy + 21.0f, text_w,
           theme_.text2, true);
      cy += 44.0f;
      if (needed_) {
        cy += 6.0f;
        const bool enough = free_ >= needed_;
        const std::string drive = rex::path_to_utf8(choices_.install_dir.root_name());
        const std::string space =
            fmt::format("Needs about {}. {} free on {}.", FormatBytes(needed_), FormatBytes(free_), drive);
        if (enough) {
          cy += Text(rt, measure, space, f_small_.Get(), x0, cy, inner_w, theme_.text2);
        } else {
          cy += Status(rt, measure, x0, cy, inner_w, false, false,
                       space + " Free some space or pick another drive.");
        }
      }
      cards_now_.push_back({top, cy + 14.0f - top});
      y = cy + 14.0f + 6.0f;
    }
    if (!options_.in_place) {
      const float top = y;
      float cy = y + 10.0f;
      Text(rt, measure, "Desktop shortcut", f_body_.Get(), x0, cy + 10.0f, inner_w - 120.0f, theme_.text, true);
      Toggle(rt, measure, kToggleDesktop, kWidth - kMargin - kPad - 40.0f, cy + 10.0f, choices_.desktop_shortcut);
      cy += 40.0f;
      Text(rt, measure, "Start menu shortcut", f_body_.Get(), x0, cy + 10.0f, inner_w - 120.0f, theme_.text,
           true);
      Toggle(rt, measure, kToggleStartMenu, kWidth - kMargin - kPad - 40.0f, cy + 10.0f,
             choices_.start_menu_shortcut);
      cy += 40.0f;
      cards_now_.push_back({top, cy + 10.0f - top});
      y = cy + 10.0f + 6.0f;
    }
  } else {
    const float top = y;
    float cy = y + 16.0f;
    if (page_ == Page::kInstalling) {
      std::lock_guard<std::mutex> lock(mutex_);
      double total = 0, done = 0;
      for (size_t i = 0; i < steps_.size(); ++i) {
        total += steps_[i].weight;
        if (i < step_index_) {
          done += steps_[i].weight;
        } else if (i == step_index_) {
          done += steps_[i].weight * step_fraction_;
        }
      }
      const double fraction = total > 0 ? done / total : 0;
      const std::string label = step_index_ < steps_.size() ? steps_[step_index_].label : std::string("Finishing");
      cy += Text(rt, measure, label, f_strong_.Get(), x0, cy, inner_w - 60.0f, theme_.text, true);
      Text(rt, measure, fmt::format("{}%", int(fraction * 100.0)), f_body_.Get(), kWidth - kMargin - kPad - 60.0f,
           cy - 20.0f, 60.0f, theme_.text2, true);
      cy += 12.0f;
      if (!measure) {
        const D2D1_RECT_F track = D2D1::RectF(x0, cy, x0 + inner_w, cy + 4.0f);
        draw_brush_->SetColor(theme_.track);
        rt->FillRoundedRectangle(D2D1::RoundedRect(track, 2.0f, 2.0f), draw_brush_);
        if (fraction > 0) {
          draw_brush_->SetColor(theme_.accent);
          rt->FillRoundedRectangle(
              D2D1::RoundedRect(D2D1::RectF(x0, cy, x0 + std::max(4.0f, float(inner_w * fraction)), cy + 4.0f), 2.0f,
                                2.0f),
              draw_brush_);
        }
      }
      cy += 4.0f + 10.0f;
      cy += std::max(16.0f, Text(rt, measure, detail_.empty() ? std::string(" ") : detail_, f_small_.Get(), x0, cy,
                                 inner_w, theme_.text2, true));
    } else if (page_ == Page::kDone) {
      cy += Status(rt, measure, x0, cy, inner_w, true, false, options_.game_name + " is installed.");
      if (!options_.done_text.empty()) {
        cy += 6.0f;
        cy += Text(rt, measure, options_.done_text, f_small_.Get(), x0 + 24.0f, cy, inner_w - 24.0f, theme_.text2);
      }
    } else {
      std::string error;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        error = error_;
      }
      cy += Status(rt, measure, x0, cy, inner_w, false, false,
                   error == "Stopped." ? std::string("The installation was stopped.")
                                       : std::string("The installation didn't finish."));
      if (error != "Stopped.") {
        cy += 6.0f;
        cy += Text(rt, measure, error, f_small_.Get(), x0 + 24.0f, cy, inner_w - 24.0f, theme_.text);
      }
      cy += 6.0f;
      cy += Text(rt, measure, "Nothing on your discs was changed. You can try again.", f_small_.Get(), x0 + 24.0f,
                 cy, inner_w - 24.0f, theme_.text2);
    }
    cards_now_.push_back({top, cy + 16.0f - top});
    y = cy + 16.0f + 6.0f;
  }

  // Footer: the secondary button, then the primary (accent) one on the right.
  y += 12.0f;
  const D2D1_RECT_F primary =
      D2D1::RectF(kWidth - kMargin - kButtonW - 16.0f, y, kWidth - kMargin, y + kButtonH);
  const D2D1_RECT_F secondary = D2D1::RectF(primary.left - 8.0f - kButtonW - 16.0f, y, primary.left - 8.0f,
                                            y + kButtonH);
  switch (page_) {
    case Page::kChoose:
      Button(rt, measure, kSecondary, secondary, "Cancel", false, true);
      Button(rt, measure, kPrimary, primary, "Install", true, CanInstall());
      break;
    case Page::kInstalling:
      Button(rt, measure, kSecondary, primary, "Cancel", false, true);
      break;
    case Page::kDone:
      Button(rt, measure, kSecondary, secondary, "Close", false, true);
      Button(rt, measure, kPrimary, primary, "Play", true, true);
      break;
    case Page::kFailed:
      Button(rt, measure, kSecondary, secondary, "Close", false, true);
      Button(rt, measure, kPrimary, primary, options_.run_at_once ? "Try again" : "Back", true, true);
      break;
  }
  y += kButtonH + kMargin;
  if (measure) {
    cards_ = cards_now_;
  }
  return y;
}

bool SetupWindow::CreateDeviceResources() {
  if (target_) {
    return true;
  }
  RECT rc;
  GetClientRect(hwnd_, &rc);
  D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
  props.dpiX = props.dpiY = float(dpi_);
  if (FAILED(d2d_->CreateHwndRenderTarget(
          props, D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(UINT32(rc.right), UINT32(rc.bottom))),
          &target_))) {
    return false;
  }
  target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
  target_->CreateSolidColorBrush(theme_.text, &brush_);
  return true;
}

void SetupWindow::Paint() {
  PAINTSTRUCT ps;
  BeginPaint(hwnd_, &ps);
  if (CreateDeviceResources()) {
    target_->BeginDraw();
    draw_brush_ = brush_.Get();
    // Two passes: layout (where the cards go), then everything, cards first.
    Draw(target_.Get(), true);
    const float h = Draw(target_.Get(), false);
    if (target_->EndDraw() == D2DERR_RECREATE_TARGET) {
      target_.Reset();
      brush_.Reset();
    }
    if (std::abs(h - content_h_) > 0.5f) {
      content_h_ = h;
      FitWindow();
    }
  }
  EndPaint(hwnd_, &ps);
}

void SetupWindow::FitWindow() {
  RECT r{0, 0, LONG(std::lround(kWidth * dpi_ / 96.0f)), LONG(std::lround(content_h_ * dpi_ / 96.0f))};
  const DWORD style = DWORD(GetWindowLongPtrW(hwnd_, GWL_STYLE));
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi_);
  RECT now;
  GetWindowRect(hwnd_, &now);
  SetWindowPos(hwnd_, nullptr, now.left, now.top, r.right - r.left, r.bottom - r.top,
               SWP_NOZORDER | SWP_NOACTIVATE);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SetupWindow::Snap(const std::string& name) {
  const std::string dir = REXCVAR_GET(setup_test_snap_dir);
  if (dir.empty()) {
    return;
  }
  ComPtr<IWICImagingFactory> wic;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
    return;
  }
  // Measured first, so the picture has the window's height.
  ComPtr<IWICBitmap> probe;
  wic->CreateBitmap(8, 8, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &probe);
  ComPtr<ID2D1RenderTarget> probe_rt;
  d2d_->CreateWicBitmapRenderTarget(probe.Get(), D2D1::RenderTargetProperties(), &probe_rt);
  const float h = probe_rt ? Draw(probe_rt.Get(), true) : content_h_;
  const UINT w_px = UINT(kWidth), h_px = UINT(std::ceil(h));
  ComPtr<IWICBitmap> bitmap;
  if (FAILED(wic->CreateBitmap(w_px, h_px, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap))) {
    return;
  }
  D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
      96.0f, 96.0f);
  ComPtr<ID2D1RenderTarget> rt;
  if (FAILED(d2d_->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt))) {
    return;
  }
  ComPtr<ID2D1SolidColorBrush> brush;
  rt->CreateSolidColorBrush(theme_.text, &brush);
  rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  ID2D1SolidColorBrush* saved = draw_brush_;
  draw_brush_ = brush.Get();
  rt->BeginDraw();
  Draw(rt.Get(), false);
  rt->EndDraw();
  draw_brush_ = saved;
  std::error_code ec;
  fs::create_directories(fs::u8path(dir), ec);
  const fs::path file = fs::u8path(dir) / fmt::format("{:02}_{}.png", snap_count_++, name);
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapEncoder> encoder;
  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) ||
      FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
      FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
      FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))) {
    return;
  }
  frame->SetSize(w_px, h_px);
  WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
  frame->SetPixelFormat(&format);
  frame->WriteSource(bitmap.Get(), nullptr);
  frame->Commit();
  encoder->Commit();
  REXLOG_INFO("Setup: page picture {}", rex::path_to_utf8(file));
}

void SetupWindow::CheckSlot(size_t slot) {
  const fs::path& p = choices_.discs[slot];
  checked_[slot] = !p.empty();
  checks_[slot] = p.empty() || !options_.check_disc ? DiscCheck{} : options_.check_disc(slot, p);
  if (!p.empty()) {
    REXLOG_INFO("Setup: {} {} - {}", options_.discs[slot].label, rex::path_to_utf8(p), checks_[slot].message);
  }
  if (!p.empty() && checks_[slot].ok && options_.disc_art && art_bytes_.empty()) {
    TakeArt(options_.disc_art(slot, p));
  }
}

void SetupWindow::TakeArt(const std::vector<uint8_t>& bytes) {
  if (bytes.empty()) {
    return;
  }
  art_bytes_ = bytes;
  ApplyArt();
}

// The picture as a bitmap for drawing and as the window's icons (title bar, taskbar, Alt+Tab).
void SetupWindow::ApplyArt() {
  if (!hwnd_ || art_bytes_.empty() || art_) {
    return;
  }
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapDecoder> decoder;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICFormatConverter> converter;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateStream(&stream)) ||
      FAILED(stream->InitializeFromMemory(art_bytes_.data(), DWORD(art_bytes_.size()))) ||
      FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
      FAILED(decoder->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&converter)) ||
      FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom)) ||
      FAILED(wic->CreateBitmapFromSource(converter.Get(), WICBitmapCacheOnLoad, &art_))) {
    REXLOG_WARN("Setup: the game's picture can't be decoded");
    art_.Reset();
    return;
  }
  // PNG bytes are an icon resource as they are (Windows Vista and later).
  const UINT dpi = GetDpiForWindow(hwnd_);
  const int size_big = GetSystemMetricsForDpi(SM_CXICON, dpi);
  const int size_small = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
  art_icon_big_ = CreateIconFromResourceEx(art_bytes_.data(), DWORD(art_bytes_.size()), TRUE, 0x00030000, size_big,
                                           size_big, LR_DEFAULTCOLOR);
  art_icon_small_ = CreateIconFromResourceEx(art_bytes_.data(), DWORD(art_bytes_.size()), TRUE, 0x00030000,
                                             size_small, size_small, LR_DEFAULTCOLOR);
  if (art_icon_big_) {
    SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(art_icon_big_));
  }
  if (art_icon_small_) {
    SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(art_icon_small_));
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SetupWindow::UpdateSpace() {
  needed_ = options_.space_needed ? options_.space_needed(choices_) : 0;
  free_ = FreeSpace(choices_.install_dir);
}

bool SetupWindow::CanInstall() const {
  for (size_t i = 0; i < options_.discs.size(); ++i) {
    const bool given = !choices_.discs[i].empty();
    if (!given && !options_.discs[i].optional) {
      return false;
    }
    if (given && !checks_[i].ok) {
      return false;
    }
  }
  return !choices_.install_dir.empty() && (!needed_ || free_ >= needed_);
}

void SetupWindow::PickDisc(size_t slot, bool folder_pick) {
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
    return;
  }
  if (folder_pick) {
    FILEOPENDIALOGOPTIONS flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(Wide("Select the game folder (" + options_.discs[slot].label + ")").c_str());
  } else {
    const COMDLG_FILTERSPEC filters[] = {{L"Disc images (*.iso)", L"*.iso"}, {L"All files", L"*.*"}};
    dialog->SetFileTypes(2, filters);
    dialog->SetTitle(Wide("Select " + options_.discs[slot].label).c_str());
  }
  if (!choices_.discs[slot].empty()) {
    ComPtr<IShellItem> folder;
    if (SUCCEEDED(SHCreateItemFromParsingName(choices_.discs[slot].parent_path().c_str(), nullptr,
                                              IID_PPV_ARGS(&folder)))) {
      dialog->SetFolder(folder.Get());
    }
  }
  if (FAILED(dialog->Show(hwnd_))) {
    return;
  }
  ComPtr<IShellItem> item;
  PWSTR raw = nullptr;
  if (FAILED(dialog->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) {
    return;
  }
  choices_.discs[slot] = fs::path(raw);
  CoTaskMemFree(raw);
  CheckSlot(slot);
  if (options_.find_disc && checks_[slot].ok) {
    for (size_t i = 0; i < options_.discs.size(); ++i) {
      if (i != slot && choices_.discs[i].empty()) {
        choices_.discs[i] = options_.find_disc(i, choices_.discs[slot]);
        CheckSlot(i);
      }
    }
  }
  UpdateSpace();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SetupWindow::PickFolder() {
  ComPtr<IFileOpenDialog> dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
    return;
  }
  DWORD flags = 0;
  dialog->GetOptions(&flags);
  dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  dialog->SetTitle(L"Install location");
  if (FAILED(dialog->Show(hwnd_))) {
    return;
  }
  ComPtr<IShellItem> item;
  PWSTR raw = nullptr;
  if (FAILED(dialog->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) {
    return;
  }
  fs::path picked(raw);
  CoTaskMemFree(raw);
  // A folder of its own for the game unless the picked one already is (empty or named so).
  std::error_code ec;
  const bool empty = fs::is_directory(picked, ec) && fs::directory_iterator(picked, ec) == fs::directory_iterator();
  if (!empty && picked.filename() != fs::u8path(options_.game_name)) {
    picked /= fs::u8path(options_.game_name);
  }
  choices_.install_dir = picked;
  UpdateSpace();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SetupWindow::SetPage(Page page) {
  page_ = page;
  hover_ = pressed_ = kNone;
  KillTimer(hwnd_, kTimerId);
  if (page == Page::kInstalling) {
    SetTimer(hwnd_, kTimerId, 50, nullptr);
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
  switch (page) {
    case Page::kChoose:
      Snap("choose");
      break;
    case Page::kDone:
      Snap("done");
      break;
    case Page::kFailed:
      Snap("failed");
      break;
    case Page::kInstalling:
      break;
  }
}

void SetupWindow::StartInstall() {
  if (worker_.joinable()) {
    worker_.join();
  }
  cancel_ = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    steps_ = options_.make_steps ? options_.make_steps(choices_) : std::vector<Step>{};
    step_index_ = 0;
    step_fraction_ = 0;
    detail_.clear();
    error_.clear();
    finished_ = false;
    snapped_step_ = size_t(-1);
  }
  SetPage(Page::kInstalling);
  worker_ = std::thread([this]() { InstallThread(); });
}

void SetupWindow::InstallThread() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  std::string error;
  // The folder first: a place the player can't write to is said at once.
  std::error_code ec;
  fs::create_directories(choices_.install_dir, ec);
  const fs::path probe = choices_.install_dir / ".setup_write_test";
  if (FILE* f = rex::filesystem::OpenFile(probe, "wb")) {
    fclose(f);
    fs::remove(probe, ec);
  } else {
    error = fmt::format("Can't write to {}. Pick another install location (for example one in your user "
                        "folder).",
                        rex::path_to_utf8(choices_.install_dir));
  }
  const auto start = std::chrono::steady_clock::now();
  for (size_t i = 0; error.empty(); ++i) {
    Step* step = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (i >= steps_.size()) {
        break;
      }
      step_index_ = i;
      step_fraction_ = 0;
      detail_.clear();
      step = &steps_[i];
    }
    const auto step_start = std::chrono::steady_clock::now();
    REXLOG_INFO("Setup: {}", step->label);
    error = step->run ? step->run(*this) : std::string();
    if (error.empty() && cancel_) {
      error = "Stopped.";
    }
    REXLOG_INFO("Setup: {} - {} ({:.1f} s)", step->label, error.empty() ? std::string("done") : error,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - step_start).count());
  }
  REXLOG_INFO("Setup: {} after {:.1f} s", error.empty() ? "installed" : "stopped",
              std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    error_ = error;
    finished_ = true;
    step_index_ = steps_.size();
  }
  CoUninitialize();
  PostMessageW(hwnd_, kMsgFinished, 0, 0);
}

bool SetupWindow::ConfirmStop() {
  if (page_ != Page::kInstalling) {
    return true;
  }
  if (test_) {
    cancel_ = true;
    return true;
  }
  const int answer = MessageBoxW(hwnd_,
                                 L"Stop the installation? What was copied so far stays, so it can go on "
                                 L"from there next time.",
                                 Wide(options_.window_title.empty() ? options_.game_name + " Setup"
                                                                    : options_.window_title)
                                     .c_str(),
                                 MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
  if (answer != IDYES) {
    return false;
  }
  cancel_ = true;
  return true;
}

void SetupWindow::Close(Outcome outcome) {
  outcome_ = outcome;
  DestroyWindow(hwnd_);
}

void SetupWindow::OnClick(int id) {
  if (id >= kBrowse && id < kBrowse + int(options_.discs.size())) {
    PickDisc(size_t(id - kBrowse));
    return;
  }
  if (id >= kBrowseFolder && id < kBrowseFolder + int(options_.discs.size())) {
    PickDisc(size_t(id - kBrowseFolder), true);
    return;
  }
  if (options_.in_place && (id == kChangeDir || id == kToggleDesktop || id == kToggleStartMenu)) {
    return;
  }
  switch (id) {
    case kChangeDir:
      PickFolder();
      break;
    case kToggleDesktop:
      choices_.desktop_shortcut = !choices_.desktop_shortcut;
      InvalidateRect(hwnd_, nullptr, FALSE);
      break;
    case kToggleStartMenu:
      choices_.start_menu_shortcut = !choices_.start_menu_shortcut;
      InvalidateRect(hwnd_, nullptr, FALSE);
      break;
    case kPrimary:
      if (page_ == Page::kChoose && CanInstall()) {
        StartInstall();
      } else if (page_ == Page::kDone) {
        Close(Outcome::kPlay);
      } else if (page_ == Page::kFailed) {
        if (options_.run_at_once) {
          StartInstall();
        } else {
          SetPage(Page::kChoose);
        }
      }
      break;
    case kSecondary:
      if (page_ == Page::kInstalling) {
        ConfirmStop();  // the thread ends, then the failed page shows "stopped"
      } else {
        Close(Outcome::kClosed);
      }
      break;
    default:
      break;
  }
}

LRESULT CALLBACK SetupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    static_cast<SetupWindow*>(cs->lpCreateParams)->hwnd_ = hwnd;
  }
  auto* self = reinterpret_cast<SetupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!self) {
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  return self->Handle(msg, wp, lp);
}

LRESULT SetupWindow::Handle(UINT msg, WPARAM wp, LPARAM lp) {
  auto hit = [&](LPARAM l) {
    const float x = float(short(LOWORD(l))) * 96.0f / float(dpi_);
    const float y = float(short(HIWORD(l))) * 96.0f / float(dpi_);
    for (const auto& h : hot_) {
      if (h.enabled && x >= h.r.left && x < h.r.right && y >= h.r.top && y < h.r.bottom) {
        return h.id;
      }
    }
    return int(kNone);
  };
  switch (msg) {
    case WM_PAINT:
      Paint();
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_SIZE:
      if (target_) {
        target_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
      }
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_DPICHANGED: {
      dpi_ = HIWORD(wp);
      target_.Reset();
      brush_.Reset();
      const RECT* r = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      FitWindow();
      return 0;
    }
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
      if (REXCVAR_GET(setup_test_theme).empty()) {
        theme_ = MakeTheme(SystemDark());
        BOOL dark = theme_.dark;
        DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      break;
    case WM_MOUSEMOVE: {
      const int h = hit(lp);
      if (h != hover_) {
        hover_ = h;
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
      TrackMouseEvent(&tme);
      SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(h != kNone ? 32649 /* IDC_HAND */ : 32512 /* IDC_ARROW */)));
      return 0;
    }
    case WM_MOUSELEAVE:
      hover_ = pressed_ = kNone;
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT) {
        return TRUE;  // set in WM_MOUSEMOVE
      }
      break;
    case WM_LBUTTONDOWN:
      pressed_ = hit(lp);
      SetCapture(hwnd_);
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_LBUTTONUP: {
      ReleaseCapture();
      const int id = hit(lp);
      const int was = pressed_;
      pressed_ = kNone;
      InvalidateRect(hwnd_, nullptr, FALSE);
      if (id != kNone && id == was) {
        OnClick(id);
      }
      return 0;
    }
    case WM_KEYDOWN:
      if (wp == VK_RETURN) {
        OnClick(page_ == Page::kInstalling ? int(kNone) : int(kPrimary));
        return 0;
      }
      if (wp == VK_ESCAPE) {
        OnClick(kSecondary);
        return 0;
      }
      break;
    case WM_TIMER: {
      InvalidateRect(hwnd_, nullptr, FALSE);
      size_t index;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        index = step_index_;
      }
      if (index != snapped_step_ && index < steps_.size()) {
        snapped_step_ = index;
        Snap(fmt::format("installing_{}", index + 1));
      }
      return 0;
    }
    case kMsgFinished: {
      if (worker_.joinable()) {
        worker_.join();
      }
      std::string error;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        error = error_;
      }
      if (error.empty() && options_.play_when_done) {
        Close(Outcome::kPlay);  // straight on, no Done page
        return 0;
      }
      SetPage(error.empty() ? Page::kDone : Page::kFailed);
      if (test_) {
        Close(error.empty() && REXCVAR_GET(setup_test_play) ? Outcome::kPlay : Outcome::kClosed);
      } else if (error.empty()) {
        SetForegroundWindow(hwnd_);
        FlashWindow(hwnd_, TRUE);
      }
      return 0;
    }
    case WM_CLOSE:
      if (page_ == Page::kInstalling) {
        if (ConfirmStop()) {
          if (worker_.joinable()) {
            worker_.join();
          }
          Close(Outcome::kClosed);
        }
        return 0;
      }
      Close(Outcome::kClosed);
      return 0;
    case WM_DESTROY:
      KillTimer(hwnd_, kTimerId);
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd_, msg, wp, lp);
}

Outcome SetupWindow::Run(Choices* chosen) {
  const std::string theme = REXCVAR_GET(setup_test_theme);
  theme_ = MakeTheme(theme == "dark" ? true : theme == "light" ? false : SystemDark());
  choices_ = options_.preset;
  choices_.discs.resize(options_.discs.size());
  checks_.assign(options_.discs.size(), DiscCheck{});
  checked_.assign(options_.discs.size(), false);
  if (options_.in_place) {
    choices_.desktop_shortcut = false;
    choices_.start_menu_shortcut = false;
  }
  if (choices_.install_dir.empty()) {
    choices_.install_dir = options_.default_install_dir.empty()
                               ? KnownFolder(FOLDERID_UserProgramFiles) / fs::u8path(options_.game_name)
                               : options_.default_install_dir;
  }
  // Tests: "disc1|disc2|folder".
  const std::string test = REXCVAR_GET(setup_test_choices);
  test_ = !test.empty();
  if (test_) {
    size_t at = 0;
    std::vector<std::string> parts;
    while (true) {
      const size_t bar = test.find('|', at);
      parts.push_back(test.substr(at, bar == std::string::npos ? std::string::npos : bar - at));
      if (bar == std::string::npos) {
        break;
      }
      at = bar + 1;
    }
    for (size_t i = 0; i < options_.discs.size() && i < parts.size(); ++i) {
      choices_.discs[i] = fs::u8path(parts[i]);
    }
    if (parts.size() > options_.discs.size() && !parts.back().empty() && !options_.in_place) {
      choices_.install_dir = fs::u8path(parts.back());
    }
  }
  for (size_t i = 0; i < options_.discs.size(); ++i) {
    CheckSlot(i);
  }
  UpdateSpace();

  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf())) ||
      FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) {
    return Outcome::kUnavailable;
  }
  CreateFormats();

  const HINSTANCE instance = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = instance;
  wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512) /* IDC_ARROW */);
  wc.lpszClassName = L"RexNativeSetup";
  wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
  RegisterClassExW(&wc);

  // Centred on the screen with the mouse, sized for its DPI.
  POINT cursor{};
  GetCursorPos(&cursor);
  HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{sizeof(mi)};
  GetMonitorInfoW(monitor, &mi);
  UINT mdpi_x = 96, mdpi_y = 96;
  using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
  if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
    if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"))) {
      fn(monitor, 0, &mdpi_x, &mdpi_y);
    }
  }
  dpi_ = mdpi_x;
  content_h_ = 560.0f;  // a first height: the window is resized to its contents when drawn
  const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
  RECT r{0, 0, LONG(kWidth * dpi_ / 96.0f), LONG(content_h_ * dpi_ / 96.0f)};
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi_);
  const int w = r.right - r.left, h = r.bottom - r.top;
  const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
  const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;
  const std::wstring title =
      Wide(options_.window_title.empty() ? options_.game_name + " Setup" : options_.window_title);
  hwnd_ = CreateWindowExW(0, wc.lpszClassName, title.c_str(), style, x, y, w, h, nullptr, nullptr, instance, this);
  if (!hwnd_) {
    return Outcome::kUnavailable;
  }
  dpi_ = GetDpiForWindow(hwnd_);
  if (art_bytes_.empty()) {
    art_bytes_ = options_.art;
  }
  ApplyArt();
  BOOL dark = theme_.dark;
  DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
  const COLORREF caption = RGB(BYTE(theme_.bg.r * 255), BYTE(theme_.bg.g * 255), BYTE(theme_.bg.b * 255));
  DwmSetWindowAttribute(hwnd_, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
  ShowWindow(hwnd_, test_ ? SW_SHOWNOACTIVATE : SW_SHOW);
  UpdateWindow(hwnd_);
  if (!test_) {
    SetForegroundWindow(hwnd_);
  }
  if (options_.run_at_once) {
    StartInstall();
  } else {
    SetPage(Page::kChoose);
    if (test_) {
      if (CanInstall()) {
        StartInstall();
      } else {
        REXLOG_WARN("Setup: test choices can't be installed");
        Close(Outcome::kClosed);
      }
    }
  }

  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  if (worker_.joinable()) {
    cancel_ = true;
    worker_.join();
  }
  target_.Reset();
  brush_.Reset();
  if (art_icon_big_) {
    DestroyIcon(art_icon_big_);
  }
  if (art_icon_small_) {
    DestroyIcon(art_icon_small_);
  }
  UnregisterClassW(wc.lpszClassName, instance);
  if (chosen) {
    *chosen = choices_;
  }
  return outcome_;
}

}  // namespace

Outcome Run(const Options& options, Choices* chosen) {
  const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const DPI_AWARENESS_CONTEXT previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  Outcome outcome;
  {
    SetupWindow window(options);
    outcome = window.Run(chosen);
  }
  if (previous) {
    SetThreadDpiAwarenessContext(previous);
  }
  if (SUCCEEDED(init)) {
    CoUninitialize();
  }
  return outcome;
}

#endif  // REX_PLATFORM_WIN32

}  // namespace rex::ui::setup
