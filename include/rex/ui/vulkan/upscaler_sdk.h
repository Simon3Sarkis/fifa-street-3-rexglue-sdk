/**
 * The graphics card makers' temporal upscalers on Vulkan: NVIDIA DLSS, AMD FSR 3.1 / FSR 4 and
 * Intel XeSS. Each needs its maker's own runtime (nvngx_dlss.dll, amd_fidelityfx_loader_vk.dll +
 * amd_fidelityfx_upscaler_vk.dll, libxess.dll) next to the program; without the files nothing here
 * changes anything. After the Super Odyssey PC Recomp's integrations (MIT).
 *
 * What this graphics card and driver can run is found out in the background after the start
 * (NVIDIA's check alone takes over a second), so a settings page can grey out the rest.
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::ui::vulkan {
class VulkanDevice;
class VulkanInstance;
}  // namespace rex::ui::vulkan

namespace rex::ui::vulkan::upscaler_sdk {

enum class Kind : uint32_t { kOff, kDlss, kFsr3, kFsr4, kXess, kCount };
// "off", "dlss", "fsr3", "fsr4", "xess"; anything else is off.
Kind ParseKind(std::string_view name);
const char* KindTitle(Kind kind);

enum class State : uint32_t {
  kChecking,
  kAvailable,
  kNoRuntime,    // the maker's file isn't next to the program
  kUnsupported,  // this graphics card or driver can't run it
};
State GetState(Kind kind);

// ---- The Vulkan objects' creation.
// Any of the runtimes is there.
bool AnyRuntime();
bool HasRuntime(Kind kind);
void AddInstanceExtensions(std::vector<std::string>& names);
// Empty when the device lacks one of them.
void AddDeviceExtensions(const VulkanInstance& instance, VkPhysicalDevice physical_device,
                         std::vector<std::string>& names);
struct FeatureSet {
  VkPhysicalDeviceFeatures* core;
  VkPhysicalDeviceVulkan11Features* v11;
  VkPhysicalDeviceVulkan12Features* v12;
  VkPhysicalDeviceVulkan13Features* v13;
};
// Turns on what the upscalers' shaders use of what the device supports. The result, if any, goes
// to the end of the device creation chain.
void* EnableFeatures(const FeatureSet& supported, const FeatureSet& enabled);

// ---- Running. All from one thread, the one that owns the queue, except GetState.
// Starts the background check (once per device).
void StartDetection(const VulkanDevice& device);
// Before the device is destroyed, with the GPU idle.
void Shutdown();

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint32_t width = 0, height = 0;
};
struct Frame {
  Image color, depth, motion, output;  // all in VK_IMAGE_LAYOUT_GENERAL
  uint32_t width = 0, height = 0;      // the part of the inputs that is used
  float jitter[2] = {};                // pixels the picture was moved by, x right, y down
  float frame_ms = 16.667f;
  float near_z = 0.1f, far_z = 1000.0f, fov_y = 1.0f;
  float sharpness = 0.0f;
  bool reset = false;
};
// XeSS reads and writes linear colour, the others the picture as shown.
inline bool WantsLinearColor(Kind kind) { return kind == Kind::kXess; }

// The kind's context for these sizes is there (made if needed: idle() is called first when an
// older one has to go). False: this kind can't be used, its state is kUnsupported from now on.
template <typename IdleFunction>
bool Prepare(const VulkanDevice& device, Kind kind, const Frame& frame, IdleFunction&& idle);
bool IsPrepared(Kind kind, const Frame& frame);
void ReleaseContexts();
bool CreateContext(const VulkanDevice& device, Kind kind, const Frame& frame);
// Records the upscaling. The caller puts barriers around it.
bool Dispatch(const VulkanDevice& device, Kind kind, VkCommandBuffer command_buffer,
              const Frame& frame);

template <typename IdleFunction>
bool Prepare(const VulkanDevice& device, Kind kind, const Frame& frame, IdleFunction&& idle) {
  if (GetState(kind) != State::kAvailable) {
    return false;
  }
  if (IsPrepared(kind, frame)) {
    return true;
  }
  idle();
  ReleaseContexts();
  return CreateContext(device, kind, frame);
}

}  // namespace rex::ui::vulkan::upscaler_sdk
