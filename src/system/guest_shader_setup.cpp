/**
 * Guest shader setup jobs (see guest_shader_setup.h).
 */

#include <rex/system/guest_shader_setup.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>
#include <utility>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

REXCVAR_DEFINE_BOOL(guest_shader_setup_jobs, true, "GPU",
                    "Run the port's shader setup jobs: the game's own shader compiler called at "
                    "setup on known inputs, its shaders handed to the GPU before any draw; off = "
                    "the shaders are prepared when the game makes them");

namespace rex::system {

GuestShaderSetup::~GuestShaderSetup() {
  for (uint32_t address : allocations_) {
    runtime_.memory()->SystemHeapFree(address);
  }
}

uint64_t GuestShaderSetup::Call(uint32_t guest_address, std::initializer_list<uint64_t> args) {
  // Arguments 1-8 in r3...r10; 9-16 on the stack at 84(r1), 92(r1)... as the callee reads them
  // (32-bit values, the function dispatcher's stack argument path).
  uint64_t arg_values[16] = {};
  size_t arg_count = 0;
  for (uint64_t arg : args) {
    if (arg_count >= 16) {
      REXSYS_ERROR("Guest shader setup: more than 16 arguments for {:08X}", guest_address);
      return 0;
    }
    arg_values[arg_count++] = arg;
  }
  return runtime_.function_dispatcher()->Execute(thread_.thread_state(), guest_address, arg_values,
                                                 arg_count);
}

uint32_t GuestShaderSetup::Alloc(uint32_t size, uint32_t alignment) {
  uint32_t address = runtime_.memory()->SystemHeapAlloc(size, alignment);
  if (address) {
    std::memset(HostPointer(address), 0, size);
    allocations_.push_back(address);
  }
  return address;
}

uint8_t* GuestShaderSetup::HostPointer(uint32_t guest_address) const {
  return runtime_.memory()->TranslateVirtual<uint8_t*>(guest_address);
}

uint32_t GuestShaderSetup::Load32(uint32_t guest_address) const {
  return memory::load_and_swap<uint32_t>(HostPointer(guest_address));
}

void GuestShaderSetup::Store32(uint32_t guest_address, uint32_t value) const {
  memory::store_and_swap<uint32_t>(HostPointer(guest_address), value);
}

void GuestShaderSetup::PrepareShader(uint32_t type, uint32_t ucode_guest_address,
                                     uint32_t dword_count) {
  PrepareShaderWords(type, reinterpret_cast<const uint32_t*>(HostPointer(ucode_guest_address)),
                     dword_count);
}

void GuestShaderSetup::PrepareShaderWords(uint32_t type, const uint32_t* ucode_big_endian,
                                          uint32_t dword_count) {
  if (!ucode_big_endian || !dword_count || type > 1) {
    return;
  }
  IGraphicsSystem* graphics_system = runtime_.graphics_system();
  if (!graphics_system) {
    return;
  }
  graphics_system->PrepareGuestShader(type, ucode_big_endian, dword_count);
  ++prepared_count_;
}

bool RunGuestShaderSetupJob(Runtime* runtime, std::string name, GuestShaderSetupJob job) {
  if (!REXCVAR_GET(guest_shader_setup_jobs)) {
    REXSYS_INFO("Guest shader setup job '{}' not run (guest_shader_setup_jobs off)", name);
    return false;
  }
  if (!runtime || !runtime->kernel_state() || !job) {
    return false;
  }
  // The thread object keeps itself alive while it runs (the kernel holds a reference).
  auto thread = object_ref<XHostThread>(new XHostThread(
      runtime->kernel_state(), 256 * 1024, 0, [runtime, name, job = std::move(job)]() mutable {
        auto* self = static_cast<XHostThread*>(XThread::GetCurrentThread());
        const auto start = std::chrono::steady_clock::now();
        uint32_t prepared = 0;
        {
          GuestShaderSetup setup(*runtime, *self);
          job(setup);
          prepared = setup.prepared_count();
        }
        REXSYS_INFO("Guest shader setup job '{}': {} shaders prepared in {:.1f} ms", name,
                    prepared,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              start)
                        .count());
        return 0;
      }));
  thread->set_name("Guest shader setup: " + name);
  if (thread->Create() != X_STATUS_SUCCESS) {
    REXSYS_ERROR("Guest shader setup job '{}': the thread could not start", name);
    return false;
  }
  // Referenced for the rest of the session (a few jobs at most).
  static std::mutex threads_mutex;
  static std::vector<object_ref<XHostThread>> threads;
  std::lock_guard<std::mutex> lock(threads_mutex);
  threads.push_back(std::move(thread));
  return true;
}

}  // namespace rex::system
