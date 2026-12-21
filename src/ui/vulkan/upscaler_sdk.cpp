/**
 * NVIDIA DLSS, AMD FSR and Intel XeSS on Vulkan. See rex/ui/vulkan/upscaler_sdk.h.
 */

#include <rex/ui/vulkan/upscaler_sdk.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/instance.h>
#include <rex/ui/vulkan/ngx.h>

#if REX_PLATFORM_WIN32
#include <windows.h>

#include "../../../thirdparty/fsr3_sdk/api/include/vk/ffx_api_vk.h"
#include "../../../thirdparty/fsr3_sdk/upscalers/include/ffx_upscale.h"
#include "../../../thirdparty/xess/include/xess_vk.h"
#endif

namespace rex::ui::vulkan::upscaler_sdk {

namespace {

std::array<std::atomic<State>, size_t(Kind::kCount)> g_states{};

void SetState(Kind kind, State state) {
  g_states[size_t(kind)].store(state, std::memory_order_release);
}

}  // namespace

Kind ParseKind(std::string_view name) {
  return name == "dlss"   ? Kind::kDlss
         : name == "fsr3" ? Kind::kFsr3
         : name == "fsr4" ? Kind::kFsr4
         : name == "xess" ? Kind::kXess
                          : Kind::kOff;
}

const char* KindTitle(Kind kind) {
  switch (kind) {
    case Kind::kDlss:
      return "NVIDIA DLSS";
    case Kind::kFsr3:
      return "AMD FSR 3";
    case Kind::kFsr4:
      return "AMD FSR 4";
    case Kind::kXess:
      return "Intel XeSS";
    default:
      return "Off";
  }
}

State GetState(Kind kind) {
  if (kind == Kind::kOff || kind >= Kind::kCount) {
    return State::kAvailable;
  }
  if (!HasRuntime(kind)) {
    return State::kNoRuntime;
  }
  return g_states[size_t(kind)].load(std::memory_order_acquire);
}

#if REX_PLATFORM_WIN32

namespace {

std::filesystem::path RuntimePath(const wchar_t* name) {
  return rex::filesystem::GetExecutableFolder() / name;
}

HMODULE LoadRuntime(const wchar_t* name) {
  return LoadLibraryExW(RuntimePath(name).c_str(), nullptr,
                        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

template <typename T>
void GetProc(HMODULE library, const char* name, T& out) {
  out = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(library, name)));
}

// ---- NVIDIA DLSS (NGX).
struct {
  ngx::Parameters* parameters = nullptr;
  ngx::Feature* feature = nullptr;
  uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  bool started = false;
} g_dlss;

// ---- AMD FSR.
struct {
  HMODULE loader = nullptr, runtime = nullptr;
  PfnFfxCreateContext create = nullptr;
  PfnFfxDestroyContext destroy = nullptr;
  PfnFfxQuery query = nullptr;
  PfnFfxDispatch dispatch = nullptr;
  uint64_t versions[2] = {};  // FSR 3.1, FSR 4
  ffxContext context = nullptr;
  bool ml = false;
  uint32_t out_w = 0, out_h = 0;
  uint32_t last_w = 0, last_h = 0;
} g_fsr;

// ---- Intel XeSS.
struct {
  HMODULE library = nullptr;
  bool tried = false;
  bool device_ok = false;
  const VkBaseOutStructure* requested = nullptr;
  decltype(&xessGetVersion) version = nullptr;
  decltype(&xessVKGetRequiredInstanceExtensions) instance_extensions = nullptr;
  decltype(&xessVKGetRequiredDeviceExtensions) device_extensions = nullptr;
  decltype(&xessVKGetRequiredDeviceFeatures) device_features = nullptr;
  decltype(&xessVKCreateContext) create = nullptr;
  decltype(&xessVKInit) init = nullptr;
  decltype(&xessVKExecute) execute = nullptr;
  decltype(&xessDestroyContext) destroy = nullptr;
  decltype(&xessGetOptimalInputResolution) optimal = nullptr;
  decltype(&xessSetLoggingCallback) logging = nullptr;
  xess_context_handle_t context = nullptr;
  uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
  VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutable_descriptor{};
} g_xess;

// (never destroyed: a process that ends without Shutdown mustn't trip over a running thread)
std::thread* g_detection = nullptr;

bool LoadXess() {
  if (g_xess.tried) {
    return g_xess.library != nullptr;
  }
  g_xess.tried = true;
  g_xess.library = LoadRuntime(L"libxess.dll");
  if (!g_xess.library) {
    return false;
  }
  GetProc(g_xess.library, "xessGetVersion", g_xess.version);
  GetProc(g_xess.library, "xessVKGetRequiredInstanceExtensions", g_xess.instance_extensions);
  GetProc(g_xess.library, "xessVKGetRequiredDeviceExtensions", g_xess.device_extensions);
  GetProc(g_xess.library, "xessVKGetRequiredDeviceFeatures", g_xess.device_features);
  GetProc(g_xess.library, "xessVKCreateContext", g_xess.create);
  GetProc(g_xess.library, "xessVKInit", g_xess.init);
  GetProc(g_xess.library, "xessVKExecute", g_xess.execute);
  GetProc(g_xess.library, "xessDestroyContext", g_xess.destroy);
  GetProc(g_xess.library, "xessGetOptimalInputResolution", g_xess.optimal);
  GetProc(g_xess.library, "xessSetLoggingCallback", g_xess.logging);
  if (!g_xess.version || !g_xess.instance_extensions || !g_xess.device_extensions ||
      !g_xess.device_features || !g_xess.create || !g_xess.init || !g_xess.execute ||
      !g_xess.destroy) {
    REXLOG_WARN("Upscalers: libxess.dll lacks the Vulkan entry points");
    FreeLibrary(g_xess.library);
    g_xess.library = nullptr;
    return false;
  }
  xess_version_t version = {};
  g_xess.version(&version);
  REXLOG_INFO("Upscalers: Intel XeSS runtime {}.{}.{}", uint32_t(version.major),
              uint32_t(version.minor), uint32_t(version.patch));
  return true;
}

// The features XeSS asks for come as the extensions' own structures; the device is made with the
// Vulkan 1.1 / 1.2 / 1.3 ones, which may not be chained together with them: mapped onto those.
struct FeatureMapping {
  VkStructureType type;
  size_t bytes;
  uint32_t target;  // 0 core, 1 / 2 / 3 Vulkan 1.x, 4 mutable descriptors
  size_t offset;
  uint32_t count;
};
#define REX_XESS_MAP(st, type, first, last, target, aggregate, member)                          \
  {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_##st, sizeof(type), target, offsetof(aggregate, member),   \
   uint32_t((offsetof(type, last) - offsetof(type, first)) / sizeof(VkBool32) + 1)}
const FeatureMapping kFeatureMap[] = {
    REX_XESS_MAP(FEATURES_2, VkPhysicalDeviceFeatures2, features.robustBufferAccess,
                 features.inheritedQueries, 0, VkPhysicalDeviceFeatures, robustBufferAccess),
    REX_XESS_MAP(VULKAN_1_1_FEATURES, VkPhysicalDeviceVulkan11Features, storageBuffer16BitAccess,
                 shaderDrawParameters, 1, VkPhysicalDeviceVulkan11Features,
                 storageBuffer16BitAccess),
    REX_XESS_MAP(VULKAN_1_2_FEATURES, VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge,
                 subgroupBroadcastDynamicId, 2, VkPhysicalDeviceVulkan12Features,
                 samplerMirrorClampToEdge),
    REX_XESS_MAP(VULKAN_1_3_FEATURES, VkPhysicalDeviceVulkan13Features, robustImageAccess,
                 maintenance4, 3, VkPhysicalDeviceVulkan13Features, robustImageAccess),
    REX_XESS_MAP(16BIT_STORAGE_FEATURES, VkPhysicalDevice16BitStorageFeatures,
                 storageBuffer16BitAccess, storageInputOutput16, 1,
                 VkPhysicalDeviceVulkan11Features, storageBuffer16BitAccess),
    REX_XESS_MAP(8BIT_STORAGE_FEATURES, VkPhysicalDevice8BitStorageFeatures,
                 storageBuffer8BitAccess, storagePushConstant8, 2,
                 VkPhysicalDeviceVulkan12Features, storageBuffer8BitAccess),
    REX_XESS_MAP(SHADER_FLOAT16_INT8_FEATURES, VkPhysicalDeviceShaderFloat16Int8Features,
                 shaderFloat16, shaderInt8, 2, VkPhysicalDeviceVulkan12Features, shaderFloat16),
    REX_XESS_MAP(SHADER_INTEGER_DOT_PRODUCT_FEATURES,
                 VkPhysicalDeviceShaderIntegerDotProductFeatures, shaderIntegerDotProduct,
                 shaderIntegerDotProduct, 3, VkPhysicalDeviceVulkan13Features,
                 shaderIntegerDotProduct),
    REX_XESS_MAP(SUBGROUP_SIZE_CONTROL_FEATURES, VkPhysicalDeviceSubgroupSizeControlFeatures,
                 subgroupSizeControl, computeFullSubgroups, 3, VkPhysicalDeviceVulkan13Features,
                 subgroupSizeControl),
    REX_XESS_MAP(SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES,
                 VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures, shaderSubgroupExtendedTypes,
                 shaderSubgroupExtendedTypes, 2, VkPhysicalDeviceVulkan12Features,
                 shaderSubgroupExtendedTypes),
    REX_XESS_MAP(DESCRIPTOR_INDEXING_FEATURES, VkPhysicalDeviceDescriptorIndexingFeatures,
                 shaderInputAttachmentArrayDynamicIndexing, runtimeDescriptorArray, 2,
                 VkPhysicalDeviceVulkan12Features, shaderInputAttachmentArrayDynamicIndexing),
    REX_XESS_MAP(SCALAR_BLOCK_LAYOUT_FEATURES, VkPhysicalDeviceScalarBlockLayoutFeatures,
                 scalarBlockLayout, scalarBlockLayout, 2, VkPhysicalDeviceVulkan12Features,
                 scalarBlockLayout),
    REX_XESS_MAP(TIMELINE_SEMAPHORE_FEATURES, VkPhysicalDeviceTimelineSemaphoreFeatures,
                 timelineSemaphore, timelineSemaphore, 2, VkPhysicalDeviceVulkan12Features,
                 timelineSemaphore),
    REX_XESS_MAP(BUFFER_DEVICE_ADDRESS_FEATURES, VkPhysicalDeviceBufferDeviceAddressFeatures,
                 bufferDeviceAddress, bufferDeviceAddressMultiDevice, 2,
                 VkPhysicalDeviceVulkan12Features, bufferDeviceAddress),
    REX_XESS_MAP(VULKAN_MEMORY_MODEL_FEATURES, VkPhysicalDeviceVulkanMemoryModelFeatures,
                 vulkanMemoryModel, vulkanMemoryModelAvailabilityVisibilityChains, 2,
                 VkPhysicalDeviceVulkan12Features, vulkanMemoryModel),
    REX_XESS_MAP(HOST_QUERY_RESET_FEATURES, VkPhysicalDeviceHostQueryResetFeatures, hostQueryReset,
                 hostQueryReset, 2, VkPhysicalDeviceVulkan12Features, hostQueryReset),
    REX_XESS_MAP(SYNCHRONIZATION_2_FEATURES, VkPhysicalDeviceSynchronization2Features,
                 synchronization2, synchronization2, 3, VkPhysicalDeviceVulkan13Features,
                 synchronization2),
    REX_XESS_MAP(DYNAMIC_RENDERING_FEATURES, VkPhysicalDeviceDynamicRenderingFeatures,
                 dynamicRendering, dynamicRendering, 3, VkPhysicalDeviceVulkan13Features,
                 dynamicRendering),
    REX_XESS_MAP(MAINTENANCE_4_FEATURES, VkPhysicalDeviceMaintenance4Features, maintenance4,
                 maintenance4, 3, VkPhysicalDeviceVulkan13Features, maintenance4),
    REX_XESS_MAP(SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
                 VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures,
                 shaderDemoteToHelperInvocation, shaderDemoteToHelperInvocation, 3,
                 VkPhysicalDeviceVulkan13Features, shaderDemoteToHelperInvocation),
    REX_XESS_MAP(MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
                 VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT, mutableDescriptorType,
                 mutableDescriptorType, 4, VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT,
                 mutableDescriptorType),
};
#undef REX_XESS_MAP

const FeatureMapping* FindMapping(VkStructureType type) {
  for (const FeatureMapping& mapping : kFeatureMap) {
    if (mapping.type == type) {
      return &mapping;
    }
  }
  return nullptr;
}

const VkBool32* RequestedValues(const VkBaseOutStructure* structure) {
  return reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(structure) +
                                           sizeof(VkBaseOutStructure));
}

void DetectDlss(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device,
                PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa, uint32_t vendor) {
  if (!HasRuntime(Kind::kDlss)) {
    return;
  }
  const ngx::Api* api = vendor == 0x10DE ? ngx::Get() : nullptr;
  if (!api) {
    SetState(Kind::kDlss, State::kUnsupported);
    return;
  }
  const std::wstring dir = rex::filesystem::GetExecutableFolder().wstring();
  const unsigned result =
      api->init(231313132ull, dir.c_str(), instance, physical_device, device, gipa, gdpa, 0x15,
                nullptr);
  int available = 0;
  if (result == 1) {
    g_dlss.started = true;
    ngx::Parameters* capabilities = nullptr;
    if (api->capabilities(&capabilities) == 1 && capabilities) {
      ngx::Api::GetInt(capabilities, "SuperSampling.Available", &available);
      api->destroy_parameters(capabilities);
    }
    if (available &&
        (api->allocate_parameters(&g_dlss.parameters) != 1 || !g_dlss.parameters)) {
      available = 0;
    }
  }
  REXLOG_INFO("Upscalers: NVIDIA DLSS {} (NGX {:08X})", available ? "available" : "unavailable",
              result);
  SetState(Kind::kDlss, available ? State::kAvailable : State::kUnsupported);
}

void DetectFsr(VkPhysicalDevice physical_device, VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
               uint32_t vendor) {
  if (!HasRuntime(Kind::kFsr3)) {
    return;
  }
  // (the runtime first: the loader takes the copy already loaded)
  g_fsr.runtime = LoadRuntime(L"amd_fidelityfx_upscaler_vk.dll");
  g_fsr.loader = g_fsr.runtime ? LoadRuntime(L"amd_fidelityfx_loader_vk.dll") : nullptr;
  if (g_fsr.loader) {
    GetProc(g_fsr.loader, "ffxCreateContext", g_fsr.create);
    GetProc(g_fsr.loader, "ffxDestroyContext", g_fsr.destroy);
    GetProc(g_fsr.loader, "ffxQuery", g_fsr.query);
    GetProc(g_fsr.loader, "ffxDispatch", g_fsr.dispatch);
  }
  if (g_fsr.create && g_fsr.destroy && g_fsr.query && g_fsr.dispatch) {
    VkDeviceContext context = {device, physical_device, gdpa};
    uint64_t count = 16, ids[16] = {};
    const char* names[16] = {};
    ffxQueryDescGetVersions versions = {};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    versions.device = &context;
    versions.outputCount = &count;
    versions.versionIds = ids;
    versions.versionNames = names;
    const ffxReturnCode_t result = g_fsr.query(nullptr, &versions.header);
    for (uint64_t i = 0; result == 0 && i < std::min<uint64_t>(count, 16); ++i) {
      unsigned major = 0, minor = 0;
      if (names[i]) {
        std::sscanf(names[i], "%u.%u", &major, &minor);
      }
      REXLOG_INFO("Upscalers: AMD FSR {} offered", names[i] ? names[i] : "(unnamed)");
      if (major == 3 && minor == 1 && !g_fsr.versions[0]) {
        g_fsr.versions[0] = ids[i];
      }
      // FSR 4 is for AMD's own cards (RX 6000 and later: the runtime offers it where it runs).
      if (major == 4 && vendor == 0x1002 && !g_fsr.versions[1]) {
        g_fsr.versions[1] = ids[i];
      }
    }
  }
  REXLOG_INFO("Upscalers: AMD FSR 3 {}, FSR 4 {}",
              g_fsr.versions[0] ? "available" : "unavailable",
              g_fsr.versions[1] ? "available" : "unavailable");
  SetState(Kind::kFsr3, g_fsr.versions[0] ? State::kAvailable : State::kUnsupported);
  SetState(Kind::kFsr4, g_fsr.versions[1] ? State::kAvailable : State::kUnsupported);
}

void XessLog(const char* message, xess_logging_level_t level) {
  if (level >= XESS_LOGGING_LEVEL_WARNING) {
    REXLOG_WARN("Upscalers: XeSS: {}", message);
  }
}

FfxApiResource FsrResource(const Image& image, uint32_t width, uint32_t height, bool output) {
  FfxApiResource resource = {};
  resource.resource = reinterpret_cast<void*>(uintptr_t(image.image));
  resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
  switch (image.format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
      resource.description.format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
      break;
    case VK_FORMAT_R16G16_SFLOAT:
      resource.description.format = FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
      break;
    case VK_FORMAT_R32_SFLOAT:
      resource.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
      break;
    default:
      resource.description.format = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
      break;
  }
  resource.description.width = width;
  resource.description.height = height;
  resource.description.depth = 1;
  resource.description.mipCount = 1;
  resource.description.usage = output ? FFX_API_RESOURCE_USAGE_UAV : 0;
  resource.state =
      output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
  return resource;
}

// The inputs as the FSR and XeSS runtimes want them, and back.
void InputLayouts(const VulkanDevice::Functions& dfn, VkCommandBuffer command_buffer,
                  const Frame& frame, bool reading) {
  const VkImage images[3] = {frame.color.image, frame.depth.image, frame.motion.image};
  VkImageMemoryBarrier barriers[3] = {};
  for (int i = 0; i < 3; ++i) {
    VkImageMemoryBarrier& barrier = barriers[i];
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.oldLayout =
        reading ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout =
        reading ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = images[i];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  }
  dfn.vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 3,
                           barriers);
}

bool CreateDlss(const VulkanDevice& device, const Frame& frame) {
  const ngx::Api* api = ngx::Get();
  const auto& dfn = device.functions();
  const VkDevice vk_device = device.device();
  const double ratio = double(frame.output.height) / double(frame.height);
  // PerfQualityValue: 0 performance, 1 balanced, 2 quality, 3 ultra performance, 5 DLAA.
  const int quality = ratio <= 1.05   ? 5
                      : ratio <= 1.6  ? 2
                      : ratio <= 1.85 ? 1
                      : ratio <= 2.5  ? 0
                                      : 3;
  ngx::Parameters* p = g_dlss.parameters;
  ngx::Api::SetUint(p, "CreationNodeMask", 1);
  ngx::Api::SetUint(p, "VisibilityNodeMask", 1);
  ngx::Api::SetUint(p, "Width", frame.width);
  ngx::Api::SetUint(p, "Height", frame.height);
  ngx::Api::SetUint(p, "OutWidth", frame.output.width);
  ngx::Api::SetUint(p, "OutHeight", frame.output.height);
  ngx::Api::SetInt(p, "PerfQualityValue", quality);
  // Motion vectors at the input's size, inverted depth.
  ngx::Api::SetInt(p, "DLSS.Feature.Create.Flags", (1 << 1) | (1 << 3));
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_info.queueFamilyIndex = device.queue_family_graphics_compute();
  VkCommandBufferAllocateInfo cb_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cb_info.commandBufferCount = 1;
  const VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  bool made = dfn.vkCreateCommandPool(vk_device, &pool_info, nullptr, &pool) == VK_SUCCESS;
  if (made) {
    cb_info.commandPool = pool;
    made = dfn.vkAllocateCommandBuffers(vk_device, &cb_info, &cb) == VK_SUCCESS &&
           dfn.vkCreateFence(vk_device, &fence_info, nullptr, &fence) == VK_SUCCESS &&
           dfn.vkBeginCommandBuffer(cb, &begin) == VK_SUCCESS;
  }
  unsigned result = 0;
  if (made) {
    result = api->create_feature(cb, 1, p, &g_dlss.feature);
    made = dfn.vkEndCommandBuffer(cb) == VK_SUCCESS && result == 1 && g_dlss.feature;
  }
  if (made) {
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    VkResult submitted;
    {
      auto queue = device.AcquireQueue(device.queue_family_graphics_compute(), 0);
      submitted = dfn.vkQueueSubmit(queue.queue(), 1, &submit, fence);
    }
    made = submitted == VK_SUCCESS &&
           dfn.vkWaitForFences(vk_device, 1, &fence, VK_TRUE, 10000000000ull) == VK_SUCCESS;
  }
  if (fence) {
    dfn.vkDestroyFence(vk_device, fence, nullptr);
  }
  if (pool) {
    dfn.vkDestroyCommandPool(vk_device, pool, nullptr);
  }
  if (!made) {
    REXLOG_ERROR("Upscalers: DLSS for {}x{} -> {}x{} not made (NGX {:08X})", frame.width,
                 frame.height, frame.output.width, frame.output.height, result);
    return false;
  }
  g_dlss.in_w = frame.width;
  g_dlss.in_h = frame.height;
  g_dlss.out_w = frame.output.width;
  g_dlss.out_h = frame.output.height;
  return true;
}

bool CreateFsr(const VulkanDevice& device, bool ml, const Frame& frame) {
  ffxCreateBackendVKDesc backend = {};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
  backend.deviceContext = {device.device(), device.physical_device(),
                           device.vulkan_instance()->functions().vkGetDeviceProcAddr};
  ffxOverrideVersion version = {};
  version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
  version.header.pNext = &backend.header;
  version.versionId = g_fsr.versions[ml];
  ffxCreateContextDescUpscaleVersion api = {};
  api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
  api.header.pNext = &version.header;
  api.version = FFX_UPSCALER_VERSION;
  ffxCreateContextDescUpscale desc = {};
  desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  desc.header.pNext = ml ? &api.header : &version.header;
  desc.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE |
               FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
  // (any size up to the output's, so another quality mode keeps the context)
  desc.maxRenderSize = {frame.output.width, frame.output.height};
  desc.maxUpscaleSize = {frame.output.width, frame.output.height};
  const ffxReturnCode_t result = g_fsr.create(&g_fsr.context, &desc.header, nullptr);
  if (result) {
    REXLOG_ERROR("Upscalers: FSR {} context for {}x{} not made ({})", ml ? 4 : 3,
                 frame.output.width, frame.output.height, uint32_t(result));
    g_fsr.context = nullptr;
    return false;
  }
  g_fsr.ml = ml;
  g_fsr.out_w = frame.output.width;
  g_fsr.out_h = frame.output.height;
  g_fsr.last_w = g_fsr.last_h = 0;
  return true;
}

bool CreateXess(const VulkanDevice& device, const Frame& frame) {
  xess_result_t result = g_xess.create(device.vulkan_instance()->instance(),
                                       device.physical_device(), device.device(), &g_xess.context);
  if (result < 0) {
    REXLOG_ERROR("Upscalers: XeSS context not made ({})", int(result));
    g_xess.context = nullptr;
    return false;
  }
  if (g_xess.logging) {
    g_xess.logging(g_xess.context, XESS_LOGGING_LEVEL_WARNING, XessLog);
  }
  // The quality setting whose input size is the nearest (their ratios changed between versions).
  xess_quality_settings_t quality = XESS_QUALITY_SETTING_AA;
  const xess_2d_t output = {frame.output.width, frame.output.height};
  if (g_xess.optimal && frame.height != frame.output.height) {
    int64_t best = INT64_MAX;
    for (xess_quality_settings_t candidate :
         {XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS, XESS_QUALITY_SETTING_ULTRA_QUALITY,
          XESS_QUALITY_SETTING_QUALITY, XESS_QUALITY_SETTING_BALANCED,
          XESS_QUALITY_SETTING_PERFORMANCE, XESS_QUALITY_SETTING_ULTRA_PERFORMANCE}) {
      xess_2d_t size = {}, low = {}, high = {};
      if (g_xess.optimal(g_xess.context, &output, candidate, &size, &low, &high) < 0) {
        continue;
      }
      const int64_t distance = std::abs(int64_t(size.y) - int64_t(frame.height));
      if (distance < best) {
        best = distance;
        quality = candidate;
      }
    }
  }
  xess_vk_init_params_t init = {};
  init.outputResolution = output;
  init.qualitySetting = quality;
  init.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR | XESS_INIT_FLAG_INVERTED_DEPTH;
  {
    // (it uploads its network)
    auto queue = device.AcquireQueue(device.queue_family_graphics_compute(), 0);
    result = g_xess.init(g_xess.context, &init);
  }
  if (result < 0) {
    REXLOG_ERROR("Upscalers: XeSS for {}x{} -> {}x{} not made ({})", frame.width, frame.height,
                 frame.output.width, frame.output.height, int(result));
    g_xess.destroy(g_xess.context);
    g_xess.context = nullptr;
    return false;
  }
  REXLOG_INFO("Upscalers: XeSS quality setting {}", int(quality));
  g_xess.in_w = frame.width;
  g_xess.in_h = frame.height;
  g_xess.out_w = frame.output.width;
  g_xess.out_h = frame.output.height;
  return true;
}

xess_vk_image_view_info XessImage(const Image& image) {
  xess_vk_image_view_info info = {};
  info.imageView = image.view;
  info.image = image.image;
  info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  info.format = image.format;
  info.width = image.width;
  info.height = image.height;
  return info;
}

}  // namespace

bool HasRuntime(Kind kind) {
  static const std::array<bool, size_t(Kind::kCount)> present = [] {
    std::array<bool, size_t(Kind::kCount)> result{};
    auto there = [](const wchar_t* name) {
      std::error_code ec;
      return std::filesystem::is_regular_file(RuntimePath(name), ec);
    };
    result[size_t(Kind::kDlss)] = there(L"nvngx_dlss.dll");
    result[size_t(Kind::kFsr3)] =
        there(L"amd_fidelityfx_loader_vk.dll") && there(L"amd_fidelityfx_upscaler_vk.dll");
    result[size_t(Kind::kFsr4)] = result[size_t(Kind::kFsr3)];
    result[size_t(Kind::kXess)] = there(L"libxess.dll");
    return result;
  }();
  return kind != Kind::kOff && kind < Kind::kCount && present[size_t(kind)];
}

void AddInstanceExtensions(std::vector<std::string>& names) {
  if (HasRuntime(Kind::kDlss)) {
    if (const ngx::Api* api = ngx::Get()) {
      names.insert(names.end(), api->instance_extensions.begin(), api->instance_extensions.end());
    }
  }
  if (HasRuntime(Kind::kXess) && LoadXess()) {
    uint32_t count = 0, version = 0;
    const char* const* extensions = nullptr;
    if (g_xess.instance_extensions(&count, &extensions, &version) >= 0) {
      names.insert(names.end(), extensions, extensions + count);
    }
  }
}

void AddDeviceExtensions(const VulkanInstance& instance, VkPhysicalDevice physical_device,
                         std::vector<std::string>& names) {
  const auto& ifn = instance.functions();
  VkPhysicalDeviceProperties properties = {};
  ifn.vkGetPhysicalDeviceProperties(physical_device, &properties);
  if (HasRuntime(Kind::kDlss) && properties.vendorID == 0x10DE) {
    if (const ngx::Api* api = ngx::Get()) {
      names.insert(names.end(), api->device_extensions.begin(), api->device_extensions.end());
    }
  }
  g_xess.device_ok = false;
  if (!HasRuntime(Kind::kXess) || !LoadXess() ||
      instance.api_version() < VK_MAKE_API_VERSION(0, 1, 2, 0) ||
      properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0)) {
    return;
  }
  uint32_t count = 0;
  const char* const* extensions = nullptr;
  if (g_xess.device_extensions(instance.instance(), physical_device, &count, &extensions) < 0) {
    return;
  }
  uint32_t supported_count = 0;
  ifn.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &supported_count, nullptr);
  std::vector<VkExtensionProperties> supported(supported_count);
  ifn.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &supported_count,
                                           supported.data());
  for (uint32_t i = 0; i < count; ++i) {
    if (std::none_of(supported.begin(), supported.end(), [&](const VkExtensionProperties& e) {
          return !std::strcmp(e.extensionName, extensions[i]);
        })) {
      REXLOG_INFO("Upscalers: XeSS needs {}, which this driver doesn't have", extensions[i]);
      return;
    }
  }
  void* features = nullptr;
  if (g_xess.device_features(instance.instance(), physical_device, &features) < 0) {
    return;
  }
  for (auto* r = static_cast<const VkBaseOutStructure*>(features); r; r = r->pNext) {
    const FeatureMapping* mapping = FindMapping(r->sType);
    alignas(16) uint8_t data[1024] = {};
    if (!mapping || mapping->bytes > sizeof(data)) {
      REXLOG_INFO("Upscalers: XeSS asks for features unknown here (structure {})",
                  uint32_t(r->sType));
      return;
    }
    VkPhysicalDeviceFeatures2 have = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    auto* structure = reinterpret_cast<VkBaseOutStructure*>(data);
    structure->sType = r->sType;
    if (r->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
      have.pNext = structure;
    }
    ifn.vkGetPhysicalDeviceFeatures2(physical_device, &have);
    const VkBool32* wanted = RequestedValues(r);
    const VkBool32* got = r->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
                              ? reinterpret_cast<const VkBool32*>(&have.features)
                              : RequestedValues(structure);
    for (uint32_t i = 0; i < mapping->count; ++i) {
      if (wanted[i] && !got[i]) {
        REXLOG_INFO("Upscalers: XeSS needs a feature this graphics card doesn't have ({}, {})",
                    uint32_t(r->sType), i);
        return;
      }
    }
  }
  names.insert(names.end(), extensions, extensions + count);
  g_xess.requested = static_cast<const VkBaseOutStructure*>(features);
  g_xess.device_ok = true;
}

void* EnableFeatures(const FeatureSet& supported, const FeatureSet& enabled) {
  // What AMD's runtime uses, where it's supported (its providers check for themselves).
  if (HasRuntime(Kind::kFsr3)) {
#define REX_UPSCALER_FEATURE(set, name) enabled.set->name |= supported.set->name;
    REX_UPSCALER_FEATURE(core, shaderInt16)
    REX_UPSCALER_FEATURE(core, shaderInt64)
    REX_UPSCALER_FEATURE(core, shaderStorageImageReadWithoutFormat)
    REX_UPSCALER_FEATURE(core, shaderStorageImageWriteWithoutFormat)
    REX_UPSCALER_FEATURE(core, shaderStorageImageExtendedFormats)
    REX_UPSCALER_FEATURE(v11, storageBuffer16BitAccess)
    REX_UPSCALER_FEATURE(v11, uniformAndStorageBuffer16BitAccess)
    REX_UPSCALER_FEATURE(v12, shaderFloat16)
    REX_UPSCALER_FEATURE(v12, shaderInt8)
    REX_UPSCALER_FEATURE(v12, storageBuffer8BitAccess)
    REX_UPSCALER_FEATURE(v12, uniformAndStorageBuffer8BitAccess)
    REX_UPSCALER_FEATURE(v12, shaderSubgroupExtendedTypes)
    REX_UPSCALER_FEATURE(v12, timelineSemaphore)
    REX_UPSCALER_FEATURE(v12, scalarBlockLayout)
    REX_UPSCALER_FEATURE(v13, synchronization2)
    REX_UPSCALER_FEATURE(v13, maintenance4)
    REX_UPSCALER_FEATURE(v13, shaderIntegerDotProduct)
    REX_UPSCALER_FEATURE(v13, subgroupSizeControl)
    REX_UPSCALER_FEATURE(v13, computeFullSubgroups)
#undef REX_UPSCALER_FEATURE
  }
  if (!g_xess.device_ok) {
    return nullptr;
  }
  g_xess.mutable_descriptor = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
  void* const targets[] = {enabled.core, enabled.v11, enabled.v12, enabled.v13,
                           &g_xess.mutable_descriptor};
  for (const VkBaseOutStructure* r = g_xess.requested; r; r = r->pNext) {
    const FeatureMapping* mapping = FindMapping(r->sType);
    const VkBool32* wanted = RequestedValues(r);
    auto* out = reinterpret_cast<VkBool32*>(static_cast<char*>(targets[mapping->target]) +
                                            mapping->offset);
    for (uint32_t i = 0; i < mapping->count; ++i) {
      out[i] |= wanted[i];
    }
  }
  return g_xess.mutable_descriptor.mutableDescriptorType ? &g_xess.mutable_descriptor : nullptr;
}

void StartDetection(const VulkanDevice& device) {
  if (g_detection || !AnyRuntime()) {
    return;
  }
  SetState(Kind::kXess, g_xess.device_ok ? State::kAvailable : State::kUnsupported);
  const VulkanInstance& instance = *device.vulkan_instance();
  g_detection = new std::thread(
      [instance_handle = instance.instance(), physical_device = device.physical_device(),
       device_handle = device.device(), gipa = instance.functions().vkGetInstanceProcAddr,
       gdpa = instance.functions().vkGetDeviceProcAddr,
       vendor = device.properties().vendorID] {
        DetectFsr(physical_device, device_handle, gdpa, vendor);
        DetectDlss(instance_handle, physical_device, device_handle, gipa, gdpa, vendor);
      });
}

bool IsPrepared(Kind kind, const Frame& frame) {
  const uint32_t out_w = frame.output.width, out_h = frame.output.height;
  switch (kind) {
    case Kind::kDlss:
      return g_dlss.feature && g_dlss.in_w == frame.width && g_dlss.in_h == frame.height &&
             g_dlss.out_w == out_w && g_dlss.out_h == out_h;
    case Kind::kFsr3:
    case Kind::kFsr4:
      return g_fsr.context && g_fsr.ml == (kind == Kind::kFsr4) && g_fsr.out_w == out_w &&
             g_fsr.out_h == out_h;
    case Kind::kXess:
      return g_xess.context && g_xess.in_w == frame.width && g_xess.in_h == frame.height &&
             g_xess.out_w == out_w && g_xess.out_h == out_h;
    default:
      return false;
  }
}

void ReleaseContexts() {
  if (g_dlss.feature) {
    ngx::Get()->release_feature(g_dlss.feature);
    g_dlss.feature = nullptr;
  }
  if (g_fsr.context) {
    g_fsr.destroy(&g_fsr.context, nullptr);
    g_fsr.context = nullptr;
  }
  if (g_xess.context) {
    g_xess.destroy(g_xess.context);
    g_xess.context = nullptr;
  }
}

bool CreateContext(const VulkanDevice& device, Kind kind, const Frame& frame) {
  bool made = false;
  switch (kind) {
    case Kind::kDlss:
      made = CreateDlss(device, frame);
      break;
    case Kind::kFsr3:
    case Kind::kFsr4:
      made = CreateFsr(device, kind == Kind::kFsr4, frame);
      break;
    case Kind::kXess:
      made = CreateXess(device, frame);
      break;
    default:
      return false;
  }
  if (made) {
    REXLOG_INFO("Upscalers: {} {}x{} -> {}x{}", KindTitle(kind), frame.width, frame.height,
                frame.output.width, frame.output.height);
  } else {
    SetState(kind, State::kUnsupported);
  }
  return made;
}

bool Dispatch(const VulkanDevice& device, Kind kind, VkCommandBuffer command_buffer,
              const Frame& frame) {
  const auto& dfn = device.functions();
  switch (kind) {
    case Kind::kDlss: {
      auto resource = [](const Image& image, bool writable) {
        ngx::Resource r = {};
        r.data.image.view = image.view;
        r.data.image.image = image.image;
        r.data.image.range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r.data.image.format = image.format;
        r.data.image.width = image.width;
        r.data.image.height = image.height;
        r.type = 0;
        r.writable = writable;
        return r;
      };
      ngx::Resource color = resource(frame.color, false), depth = resource(frame.depth, false),
                    motion = resource(frame.motion, false), output = resource(frame.output, true);
      ngx::Parameters* p = g_dlss.parameters;
      ngx::Api::SetPtr(p, "Color", &color);
      ngx::Api::SetPtr(p, "Depth", &depth);
      ngx::Api::SetPtr(p, "MotionVectors", &motion);
      ngx::Api::SetPtr(p, "Output", &output);
      ngx::Api::SetFloat(p, "Jitter.Offset.X", frame.jitter[0]);
      ngx::Api::SetFloat(p, "Jitter.Offset.Y", frame.jitter[1]);
      ngx::Api::SetFloat(p, "Sharpness", 0.0f);
      ngx::Api::SetFloat(p, "MV.Scale.X", 1.0f);
      ngx::Api::SetFloat(p, "MV.Scale.Y", 1.0f);
      ngx::Api::SetFloat(p, "DLSS.Pre.Exposure", 1.0f);
      ngx::Api::SetFloat(p, "DLSS.Exposure.Scale", 1.0f);
      ngx::Api::SetFloat(p, "FrameTimeDeltaInMsec", frame.frame_ms);
      ngx::Api::SetUint(p, "DLSS.Render.Subrect.Dimensions.Width", frame.width);
      ngx::Api::SetUint(p, "DLSS.Render.Subrect.Dimensions.Height", frame.height);
      ngx::Api::SetInt(p, "Reset", frame.reset ? 1 : 0);
      const unsigned result =
          ngx::Get()->evaluate_feature(command_buffer, g_dlss.feature, p, nullptr);
      if (result != 1) {
        REXLOG_ERROR("Upscalers: DLSS failed ({:08X})", result);
        SetState(kind, State::kUnsupported);
        return false;
      }
      return true;
    }
    case Kind::kFsr3:
    case Kind::kFsr4: {
      ffxDispatchDescUpscale desc = {};
      desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
      desc.commandList = command_buffer;
      desc.color = FsrResource(frame.color, frame.color.width, frame.color.height, false);
      desc.depth = FsrResource(frame.depth, frame.depth.width, frame.depth.height, false);
      desc.motionVectors =
          FsrResource(frame.motion, frame.motion.width, frame.motion.height, false);
      desc.output = FsrResource(frame.output, frame.output.width, frame.output.height, true);
      desc.jitterOffset = {frame.jitter[0], frame.jitter[1]};
      desc.motionVectorScale = {1.0f, 1.0f};
      desc.renderSize = {frame.width, frame.height};
      desc.upscaleSize = {frame.output.width, frame.output.height};
      desc.enableSharpening = frame.sharpness > 0.0f;
      desc.sharpness = frame.sharpness;
      desc.frameTimeDelta = frame.frame_ms;
      desc.preExposure = 1.0f;
      desc.reset =
          frame.reset || g_fsr.last_w != frame.width || g_fsr.last_h != frame.height;
      desc.cameraNear = frame.near_z;
      desc.cameraFar = frame.far_z;
      desc.cameraFovAngleVertical = frame.fov_y;
      desc.viewSpaceToMetersFactor = 1.0f;
      desc.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
      g_fsr.last_w = frame.width;
      g_fsr.last_h = frame.height;
      InputLayouts(dfn, command_buffer, frame, true);
      const ffxReturnCode_t result = g_fsr.dispatch(&g_fsr.context, &desc.header);
      InputLayouts(dfn, command_buffer, frame, false);
      if (result) {
        REXLOG_ERROR("Upscalers: FSR failed ({})", uint32_t(result));
        SetState(kind, State::kUnsupported);
        return false;
      }
      return true;
    }
    case Kind::kXess: {
      xess_vk_execute_params_t params = {};
      params.colorTexture = XessImage(frame.color);
      params.velocityTexture = XessImage(frame.motion);
      params.depthTexture = XessImage(frame.depth);
      params.outputTexture = XessImage(frame.output);
      params.jitterOffsetX = frame.jitter[0];
      params.jitterOffsetY = frame.jitter[1];
      params.exposureScale = 1.0f;
      params.resetHistory = frame.reset;
      params.inputWidth = frame.width;
      params.inputHeight = frame.height;
      InputLayouts(dfn, command_buffer, frame, true);
      const xess_result_t result = g_xess.execute(g_xess.context, command_buffer, &params);
      InputLayouts(dfn, command_buffer, frame, false);
      if (result < 0) {
        REXLOG_ERROR("Upscalers: XeSS failed ({})", int(result));
        SetState(kind, State::kUnsupported);
        return false;
      }
      return true;
    }
    default:
      return false;
  }
}

void Shutdown() {
  if (g_detection && g_detection->joinable()) {
    g_detection->join();
  }
  delete g_detection;
  g_detection = nullptr;
  ReleaseContexts();
  if (g_dlss.parameters) {
    ngx::Get()->destroy_parameters(g_dlss.parameters);
    g_dlss.parameters = nullptr;
  }
}

#else  // The runtimes are Windows files.

bool HasRuntime(Kind) { return false; }
void AddInstanceExtensions(std::vector<std::string>&) {}
void AddDeviceExtensions(const VulkanInstance&, VkPhysicalDevice, std::vector<std::string>&) {}
void* EnableFeatures(const FeatureSet&, const FeatureSet&) { return nullptr; }
void StartDetection(const VulkanDevice&) {}
bool IsPrepared(Kind, const Frame&) { return false; }
void ReleaseContexts() {}
bool CreateContext(const VulkanDevice&, Kind, const Frame&) { return false; }
bool Dispatch(const VulkanDevice&, Kind, VkCommandBuffer, const Frame&) { return false; }
void Shutdown() {}

#endif

bool AnyRuntime() {
  return HasRuntime(Kind::kDlss) || HasRuntime(Kind::kFsr3) || HasRuntime(Kind::kXess);
}

}  // namespace rex::ui::vulkan::upscaler_sdk
