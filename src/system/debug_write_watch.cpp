/**
 * Debug tool: hardware write watchpoint on one guest address (Windows only).
 *
 * --debug_watch_guest_write=ADDR[:LEN] (hex guest virtual address, LEN 1/2/4/8, default 4).
 * A helper thread arms debug register DR0 (write, LEN bytes) in every thread of the process every
 * 250 ms; a vectored handler logs the host instruction address (RIP, also as an offset into the exe so
 * `llvm-symbolizer --obj=forza3.exe` turns it into the recompiled sub_XXXXXXXX) and the value after
 * the write. --debug_watch_guest_pattern="w1 w2@offset@seconds" instead finds the words in the
 * guest heap after a delay (no @seconds: polls from start) and watches match+offset (for objects whose address changes per run).
 * Each distinct RIP is logged for its first 4 hits, then every 1000th. Off by default;
 * changes no behaviour except the logging and the debug registers.
 */

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>

#include <cstdint>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

REXCVAR_DEFINE_STRING(debug_watch_guest_write, "", "Memory/Debug",
                      "Hex guest address[:len] to watch for writes with a hardware breakpoint; logs "
                      "the writing host instruction (debug only)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(debug_watch_guest_pattern, "", "Memory/Debug",
                      "'w1,w2,...@offset@seconds' (a word may be * for any): after the delay, find the hex big-endian words in "
                      "guest 0x00010000-0x7EFFFFFF and watch writes to match+offset (debug only)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(debug_watch_guest_file, "", "Memory/Debug",
                      "File polled every 250 ms for 'ADDR[:LEN][:rw][=VALUE]' (hex guest address; rw = reads too; "
                      "=VALUE: only writes leaving that hex word); "
                      "a new value moves the watch there (debug only)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace rex::memory {
namespace {

std::atomic<uintptr_t> watch_host_{0};
std::atomic<int> arm_generation_{0};
Memory* memory_ = nullptr;
uint32_t watch_guest_ = 0;
uint32_t watch_len_ = 4;
std::atomic<bool> watch_rw_{false};  // also break on reads
std::atomic<bool> watch_value_on_{false};  // only hits that leave this value ("=XXXXXXXX" in the file)
std::atomic<uint32_t> watch_value_{0};
uintptr_t exe_base_ = 0;
std::mutex hits_mutex_;
std::unordered_map<uintptr_t, uint64_t>* hits_ = nullptr;

// "module+offset" for a code address.
std::string Where(uintptr_t addr) {
  HMODULE mod = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(addr), &mod)) {
    return fmt::format("{:X}", addr);
  }
  char name[MAX_PATH] = {};
  GetModuleFileNameA(mod, name, MAX_PATH);
  const char* base = std::strrchr(name, '\\');
  return fmt::format("{}+{:X}", base ? base + 1 : name, addr - reinterpret_cast<uintptr_t>(mod));
}

// The writer and up to eight callers, unwound from the faulting context.
std::string Stack(const CONTEXT* start) {
  CONTEXT c = *start;
  std::string out = Where(c.Rip);
  for (int i = 0; i < 8; ++i) {
    DWORD64 image = 0;
    auto* fn = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
    if (!fn) {
      c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);  // leaf function
      c.Rsp += 8;
    } else {
      void* handler_data = nullptr;
      DWORD64 frame = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fn, &c, &handler_data, &frame, nullptr);
    }
    if (!c.Rip) break;
    out += " < " + Where(c.Rip);
  }
  return out;
}

LONG CALLBACK WatchHandler(PEXCEPTION_POINTERS ex) {
  if (ex->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP ||
      !(ex->ContextRecord->Dr6 & 1)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  uintptr_t rip = ex->ContextRecord->Rip;
  ex->ContextRecord->Dr6 = 0;
  if (watch_value_on_.load()) {
    uint32_t now = 0;
    std::memcpy(&now, reinterpret_cast<const void*>(watch_host_.load()), 4);
    if (_byteswap_ulong(now) != watch_value_.load()) return EXCEPTION_CONTINUE_EXECUTION;
  }
  uint64_t n;
  {
    std::lock_guard<std::mutex> lock(hits_mutex_);
    n = ++(*hits_)[rip];
  }
  if (n <= 4 || n % 1000 == 0) {
    uint32_t raw = 0;
    std::memcpy(&raw, reinterpret_cast<const void*>(watch_host_.load()), 4);
    raw = _byteswap_ulong(raw);
    float f;
    std::memcpy(&f, &raw, 4);
    REXSYS_INFO(
        "write watch {:08X}: hit {} value {:08X} ({}) thread {} at {}", watch_guest_, n, raw, f,
        GetCurrentThreadId(), Stack(ex->ContextRecord));
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

std::string watch_file_;
std::string watch_file_text_;

void PollWatchFile() {
  if (watch_file_.empty()) return;
  FILE* f = std::fopen(watch_file_.c_str(), "rb");
  if (!f) return;
  char buf[64] = {};
  size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  std::string text(buf, n);
  if (text == watch_file_text_ || text.empty()) return;
  watch_file_text_ = text;
  uint32_t guest = uint32_t(std::strtoul(text.c_str(), nullptr, 16));
  auto colon = text.find(':');
  uint32_t len = colon == std::string::npos ? 4 : uint32_t(std::strtoul(text.c_str() + colon + 1, nullptr, 10));
  if (len != 1 && len != 2 && len != 8) len = 4;
  if (!guest) return;
  watch_rw_.store(text.find("rw") != std::string::npos);
  const auto eq = text.find('=');
  watch_value_.store(eq == std::string::npos ? 0 : uint32_t(std::strtoul(text.c_str() + eq + 1, nullptr, 16)));
  watch_value_on_.store(eq != std::string::npos);
  watch_len_ = len;
  watch_guest_ = guest;
  watch_host_.store(reinterpret_cast<uintptr_t>(memory_->TranslateVirtual(guest)) & ~uintptr_t(len - 1));
  arm_generation_.fetch_add(1);
  REXSYS_INFO("write watch moved to guest {:08X} ({} bytes) from {}", guest, len, watch_file_);
}

void ArmThreads() {
  std::set<DWORD> armed;
  int generation = -1;
  const DWORD self = GetCurrentThreadId();
  const DWORD pid = GetCurrentProcessId();
  for (;;) {
    PollWatchFile();
    if (!watch_host_.load()) {
      Sleep(250);
      continue;
    }
    if (generation != arm_generation_.load()) {
      generation = arm_generation_.load();
      armed.clear();
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
      THREADENTRY32 te{};
      te.dwSize = sizeof(te);
      for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self ||
            armed.count(te.th32ThreadID)) {
          continue;
        }
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME,
                              FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != DWORD(-1)) {
          CONTEXT c{};
          c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
          if (GetThreadContext(t, &c)) {
            DWORD64 len_bits = watch_len_ == 1 ? 0 : watch_len_ == 2 ? 1 : watch_len_ == 8 ? 2 : 3;
            c.Dr0 = watch_host_.load();
            DWORD64 rw_bits = watch_rw_.load() ? 3 : 1;
            c.Dr7 = (c.Dr7 & ~DWORD64(0xF0003)) | 1 | (rw_bits << 16) | (len_bits << 18);
            if (SetThreadContext(t, &c)) armed.insert(te.th32ThreadID);
          }
          ResumeThread(t);
        }
        CloseHandle(t);
      }
      CloseHandle(snap);
    }
    Sleep(250);
  }
}

bool FindPattern(const std::vector<uint8_t>& pat, const std::vector<uint8_t>& care, int64_t offset);

// delay_s >= 0: one search after the delay. delay_s < 0: search every 200 ms until found.
void PatternThread(std::vector<uint32_t> words, std::vector<bool> wild, int64_t offset, int delay_s) {
  std::vector<uint8_t> pat, care;
  for (size_t i = 0; i < words.size(); ++i) {
    for (int b = 3; b >= 0; --b) {
      pat.push_back(uint8_t(words[i] >> (b * 8)));
      care.push_back(wild[i] ? 0 : 1);
    }
  }
  if (delay_s >= 0) {
    Sleep(DWORD(delay_s) * 1000);
    if (!FindPattern(pat, care, offset)) REXSYS_INFO("write watch pattern not found");
    return;
  }
  while (!FindPattern(pat, care, offset)) Sleep(200);
}

bool FindPattern(const std::vector<uint8_t>& pat, const std::vector<uint8_t>& care, int64_t offset) {
  // First word that is not a wildcard anchors the search.
  size_t anchor = 0;
  while (anchor + 4 <= pat.size() && !care[anchor]) anchor += 4;
  auto* lo = static_cast<uint8_t*>(memory_->TranslateVirtual(0x00010000));
  auto* hi = static_cast<uint8_t*>(memory_->TranslateVirtual(0x7F000000));  // 7F000000+ is MMIO
  for (uint8_t* p = lo; p < hi;) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
    uint8_t* end = std::min(hi, static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize);
    bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    if (readable) {
      for (uint8_t* q = p; q + pat.size() <= end; q += 4) {
        if (anchor + 4 > pat.size() || std::memcmp(q + anchor, pat.data() + anchor, 4) != 0) continue;
        bool match = true;
        for (size_t i = 0; i < pat.size() && match; ++i) match = !care[i] || q[i] == pat[i];
        if (match) {
          uint32_t guest = uint32_t(0x00010000 + (q - lo));
          watch_guest_ = uint32_t(int64_t(guest) + offset);
          watch_host_.store(reinterpret_cast<uintptr_t>(memory_->TranslateVirtual(watch_guest_)) &
                            ~uintptr_t(watch_len_ - 1));
          arm_generation_.fetch_add(1);
          REXSYS_INFO("write watch pattern found at guest {:08X}; watching {:08X}", guest,
                      watch_guest_);
          return true;
        }
      }
    }
    p = end;
  }
  return false;
}

}  // namespace

void StartDebugWriteWatch(Memory* memory) {
  memory_ = memory;
  watch_file_ = REXCVAR_GET(debug_watch_guest_file);
  if (!watch_file_.empty()) {
    exe_base_ = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    hits_ = new std::unordered_map<uintptr_t, uint64_t>();
    AddVectoredExceptionHandler(1, WatchHandler);
    std::thread(ArmThreads).detach();
    REXSYS_INFO("write watch: polling {}", watch_file_);
    return;
  }
  const std::string& pattern = REXCVAR_GET(debug_watch_guest_pattern);
  if (!pattern.empty()) {
    // "w1 w2 ...@offset@seconds"
    auto at1 = pattern.find('@');
    auto at2 = pattern.find('@', at1 + 1);
    std::vector<uint32_t> words;
    std::vector<bool> wild;
    const char* c = pattern.c_str();
    char* e = nullptr;
    for (const char* q = c; q < c + at1;) {
      if (*q == '*') {
        words.push_back(0);
        wild.push_back(true);
        ++q;
        continue;
      }
      if (!std::isxdigit(static_cast<unsigned char>(*q))) {
        ++q;  // separators: space, comma, underscore
        continue;
      }
      uint32_t w = uint32_t(std::strtoul(q, &e, 16));
      if (e == q) break;
      words.push_back(w);
      wild.push_back(false);
      q = e;
    }
    if (words.empty() || at1 == std::string::npos) {
      REXSYS_INFO("debug_watch_guest_pattern: no words in '{}'", pattern);
      return;
    }
    int64_t offset = std::strtoll(c + at1 + 1, nullptr, 0);
    int delay = at2 == std::string::npos ? -1 : std::atoi(c + at2 + 1);
    exe_base_ = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    hits_ = new std::unordered_map<uintptr_t, uint64_t>();
    AddVectoredExceptionHandler(1, WatchHandler);
    std::thread(ArmThreads).detach();
    std::thread(PatternThread, words, wild, offset, delay).detach();
    REXSYS_INFO("write watch pattern: {} words, offset {}, after {} s", words.size(), offset, delay);
    return;
  }
  const std::string& text = REXCVAR_GET(debug_watch_guest_write);
  if (text.empty()) return;
  watch_guest_ = uint32_t(std::strtoul(text.c_str(), nullptr, 16));
  auto colon = text.find(':');
  if (colon != std::string::npos) watch_len_ = uint32_t(std::strtoul(text.c_str() + colon + 1, nullptr, 10));
  if (watch_len_ != 1 && watch_len_ != 2 && watch_len_ != 8) watch_len_ = 4;
  watch_host_.store(reinterpret_cast<uintptr_t>(memory->TranslateVirtual(watch_guest_)) &
                    ~uintptr_t(watch_len_ - 1));
  exe_base_ = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  hits_ = new std::unordered_map<uintptr_t, uint64_t>();
  AddVectoredExceptionHandler(1, WatchHandler);
  std::thread(ArmThreads).detach();
  REXSYS_INFO("write watch on guest {:08X} (host {:016X}, {} bytes), exe base {:016X}",
              watch_guest_, watch_host_.load(), watch_len_, exe_base_);
}

}  // namespace rex::memory

#else
namespace rex::memory {
void StartDebugWriteWatch(Memory*) {}
}  // namespace rex::memory
#endif
