/**
 * NVIDIA NGX (DLSS) on Vulkan: the driver's NGX core, found at start so the Vulkan instance and
 * device get the extensions it needs. The NGX SDK itself isn't used: the driver's exports are
 * called directly, as in the Super Mario Odyssey port (MIT, Peiikai / LAS Recomp). The DLSS model
 * (nvngx_dlss.dll) is NVIDIA's and the player downloads it; it sits next to the program.
 */

#pragma once

#include <string>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::ui::vulkan::ngx {

struct Parameters {
  void* const* methods;
};
struct Feature;

struct Api {
  void* library = nullptr;
  unsigned (*init)(unsigned long long app_id, const wchar_t* path, VkInstance, VkPhysicalDevice,
                   VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, unsigned api,
                   const void* info) = nullptr;
  unsigned (*required_extensions)(unsigned* instance_count, const char*** instance,
                                  unsigned* device_count, const char*** device) = nullptr;
  unsigned (*capabilities)(Parameters** out) = nullptr;
  unsigned (*destroy_parameters)(Parameters*) = nullptr;
  unsigned (*shutdown)(VkDevice) = nullptr;
  unsigned (*allocate_parameters)(Parameters** out) = nullptr;
  unsigned (*create_feature)(VkCommandBuffer, int feature, Parameters*, Feature** out) = nullptr;
  unsigned (*evaluate_feature)(VkCommandBuffer, const Feature*, const Parameters*,
                               void* callback) = nullptr;
  unsigned (*release_feature)(Feature*) = nullptr;
  std::vector<std::string> instance_extensions;
  std::vector<std::string> device_extensions;

  // The driver's parameter interface (MSVC vtable slots).
  static void SetPtr(Parameters* p, const char* name, void* value) {
    reinterpret_cast<void (*)(Parameters*, const char*, void*)>(p->methods[0])(p, name, value);
  }
  static void SetInt(Parameters* p, const char* name, int value) {
    reinterpret_cast<void (*)(Parameters*, const char*, int)>(p->methods[3])(p, name, value);
  }
  static void SetUint(Parameters* p, const char* name, unsigned value) {
    reinterpret_cast<void (*)(Parameters*, const char*, unsigned)>(p->methods[4])(p, name, value);
  }
  static void SetFloat(Parameters* p, const char* name, float value) {
    reinterpret_cast<void (*)(Parameters*, const char*, float)>(p->methods[6])(p, name, value);
  }
  static unsigned GetInt(Parameters* p, const char* name, int* value) {
    return reinterpret_cast<unsigned (*)(Parameters*, const char*, int*)>(p->methods[11])(p, name,
                                                                                          value);
  }
};

// The NGX core when the driver has one (Windows, NVIDIA driver; cvar vulkan_ngx), loaded on the
// first call. nullptr otherwise.
const Api* Get();

// A resource as NGX's Vulkan path takes it (NVSDK_NGX_Resource_VK).
struct Resource {
  union {
    struct {
      VkImageView view;
      VkImage image;
      VkImageSubresourceRange range;
      VkFormat format;
      unsigned width, height;
    } image;
    struct {
      VkBuffer buffer;
      unsigned size;
    } buffer;
  } data;
  int type;  // 0 image view, 1 buffer
  bool writable;
};

}  // namespace rex::ui::vulkan::ngx
