/**
 * Debug tool: hardware write watchpoint on one guest address (Windows only).
 *
 * --debug_watch_guest_write=ADDR[:LEN] (hex guest virtual address, LEN 1/2/4/8, default 4).
 * A helper thread arms debug register DR0 (write, LEN bytes) in every thread of the process every
 * 250 ms; a vectored handler logs the host instruction address (RIP, also as an offset into the exe so
 * `llvm-symbolizer --obj=forza3.exe` turns it into the recompiled sub_XXXXXXXX) and the value after
 * the write. Each distinct RIP is logged for its first 4 hits, then every 1000th. Off by default;
 * changes no behaviour except the logging and the debug registers.
 */

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

REXCVAR_DEFINE_STRING(debug_watch_guest_write, "", "Memory/Debug",
                      "Hex guest address[:len] to watch for writes with a hardware breakpoint; logs "
                      "the writing host instruction (debug only)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

namespace rex::memory {
namespace {

uintptr_t watch_host_ = 0;
uint32_t watch_guest_ = 0;
uint32_t watch_len_ = 4;
uintptr_t exe_base_ = 0;
std::mutex hits_mutex_;
std::unordered_map<uintptr_t, uint64_t>* hits_ = nullptr;

LONG CALLBACK WatchHandler(PEXCEPTION_POINTERS ex) {
  if (ex->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP ||
      !(ex->ContextRecord->Dr6 & 1)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  uintptr_t rip = ex->ContextRecord->Rip;
  ex->ContextRecord->Dr6 = 0;
  uint64_t n;
  {
    std::lock_guard<std::mutex> lock(hits_mutex_);
    n = ++(*hits_)[rip];
  }
  if (n <= 4 || n % 1000 == 0) {
    uint32_t raw = 0;
    std::memcpy(&raw, reinterpret_cast<const void*>(watch_host_), 4);
    raw = _byteswap_ulong(raw);
    float f;
    std::memcpy(&f, &raw, 4);
    REXSYS_INFO(
        "write watch {:08X}: hit {} rip {:016X} exe+{:X} value {:08X} ({}) thread {}", watch_guest_,
        n, rip, rip - exe_base_, raw, f, GetCurrentThreadId());
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

void ArmThreads() {
  std::set<DWORD> armed;
  const DWORD self = GetCurrentThreadId();
  const DWORD pid = GetCurrentProcessId();
  DWORD64 len_bits = watch_len_ == 1 ? 0 : watch_len_ == 2 ? 1 : watch_len_ == 8 ? 2 : 3;
  for (;;) {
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
            c.Dr0 = watch_host_;
            c.Dr7 = (c.Dr7 & ~DWORD64(0xF0003)) | 1 | (DWORD64(1) << 16) | (len_bits << 18);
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

}  // namespace

void StartDebugWriteWatch(Memory* memory) {
  const std::string& text = REXCVAR_GET(debug_watch_guest_write);
  if (text.empty()) return;
  watch_guest_ = uint32_t(std::strtoul(text.c_str(), nullptr, 16));
  auto colon = text.find(':');
  if (colon != std::string::npos) watch_len_ = uint32_t(std::strtoul(text.c_str() + colon + 1, nullptr, 10));
  if (watch_len_ != 1 && watch_len_ != 2 && watch_len_ != 8) watch_len_ = 4;
  watch_host_ = reinterpret_cast<uintptr_t>(memory->TranslateVirtual(watch_guest_));
  watch_host_ &= ~uintptr_t(watch_len_ - 1);
  exe_base_ = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  hits_ = new std::unordered_map<uintptr_t, uint64_t>();
  AddVectoredExceptionHandler(1, WatchHandler);
  std::thread(ArmThreads).detach();
  REXSYS_INFO("write watch on guest {:08X} (host {:016X}, {} bytes), exe base {:016X}",
              watch_guest_, watch_host_, watch_len_, exe_base_);
}

}  // namespace rex::memory

#else
namespace rex::memory {
void StartDebugWriteWatch(Memory*) {}
}  // namespace rex::memory
#endif
