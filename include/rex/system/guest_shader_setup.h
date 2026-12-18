/**
 * Guest shader setup jobs: a port runs the game's own shader compiler (D3DX HLSL compilation,
 * effect creation...) once at setup, on known inputs, so the shaders the game would otherwise make
 * while it runs are handed to the GPU backend before any draw needs them.
 *
 * The job runs on its own guest thread (an XHostThread), so it can call recompiled game functions
 * through the function dispatcher with a guest stack and thread state. Each shader it obtains is
 * given to IGraphicsSystem::PrepareGuestShader: with vulkan_offline_pipelines its pipeline
 * libraries are made at once (in the background).
 *
 * Switch: cvar guest_shader_setup_jobs (default true); off = jobs are not run (the shaders are
 * then prepared when the game makes them, as before).
 *
 * Example (the game compiles HLSL with sub_82312345(source, length, profile, out_blob)):
 *
 *   rex::system::RunGuestShaderSetupJob(runtime, "hlsl", [](rex::system::GuestShaderSetup& s) {
 *     for (const auto& input : kKnownHlsl) {  // guest addresses of the sources in the image
 *       uint32_t out = s.Alloc(4);
 *       if (s.Call(0x82312345, {input.source, input.length, input.profile, out}) != 0) continue;
 *       uint32_t blob = s.Load32(out);       // the game's blob: microcode address and size
 *       s.PrepareShader(input.is_pixel ? 1 : 0, s.Load32(blob + 8), s.Load32(blob + 4) / 4);
 *     }
 *   });
 */

#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace rex {
class Runtime;
}  // namespace rex

namespace rex::system {

class XHostThread;

class GuestShaderSetup {
 public:
  GuestShaderSetup(Runtime& runtime, XHostThread& thread) : runtime_(runtime), thread_(thread) {}
  ~GuestShaderSetup();
  GuestShaderSetup(const GuestShaderSetup&) = delete;
  GuestShaderSetup& operator=(const GuestShaderSetup&) = delete;

  // Calls a guest function on the job's guest thread: integer arguments 1-8 in r3...r10, 9-16
  // (32-bit) on the stack where the callee reads them (84(r1), 92(r1)...; pass 0 for unused
  // out-pointers such as D3DXCompileShader's error and constant table buffers). Returns r3.
  uint64_t Call(uint32_t guest_address, std::initializer_list<uint64_t> args = {});

  // Guest memory (the system heap) for inputs and outputs, freed when the job ends.
  uint32_t Alloc(uint32_t size, uint32_t alignment = 0x20);
  // Host pointer to guest memory.
  uint8_t* HostPointer(uint32_t guest_address) const;
  // Big-endian guest words.
  uint32_t Load32(uint32_t guest_address) const;
  void Store32(uint32_t guest_address, uint32_t value) const;

  // Gives a shader to the GPU backend: type 0 vertex, 1 pixel; the microcode in guest memory
  // (big-endian words, as the game would pass it to the GPU).
  void PrepareShader(uint32_t type, uint32_t ucode_guest_address, uint32_t dword_count);
  // The same with the microcode in host memory (big-endian words).
  void PrepareShaderWords(uint32_t type, const uint32_t* ucode_big_endian, uint32_t dword_count);

  uint32_t prepared_count() const { return prepared_count_; }
  Runtime& runtime() const { return runtime_; }

 private:
  Runtime& runtime_;
  XHostThread& thread_;
  std::vector<uint32_t> allocations_;
  uint32_t prepared_count_ = 0;
};

using GuestShaderSetupJob = std::function<void(GuestShaderSetup& setup)>;

// Starts the job on a new guest thread and returns at once; logs the time it took and the shaders
// it prepared when it ends. Call it once the game's module is loaded (the job calls into it),
// e.g. from the port's OnPostSetup. Returns false if jobs are switched off or the thread can't
// start.
bool RunGuestShaderSetupJob(Runtime* runtime, std::string name, GuestShaderSetupJob job);

}  // namespace rex::system
