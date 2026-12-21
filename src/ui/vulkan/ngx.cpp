/**
 * NVIDIA NGX core loader. See rex/ui/vulkan/ngx.h.
 */

#include <rex/ui/vulkan/ngx.h>

#include <mutex>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

REXCVAR_DEFINE_BOOL(vulkan_ngx, true, "GPU/Vulkan",
                    "Look for the NVIDIA driver's NGX core at start (NVIDIA DLSS): when found, the "
                    "Vulkan instance and device get the extensions it needs")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::ui::vulkan::ngx {

namespace {

Api g_api;
bool g_loaded = false;

#if REX_PLATFORM_WIN32
HMODULE LoadCore() {
  wchar_t path[1024];
  DWORD bytes = sizeof(path);
  HMODULE library = nullptr;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                   L"FullPath", RRF_RT_REG_SZ, nullptr, path, &bytes) == ERROR_SUCCESS &&
      wcslen(path) + 12 < std::size(path)) {
    wcscat(path, L"\\_nvngx.dll");
    library = LoadLibraryExW(path, nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  }
  if (library) {
    return library;
  }
  // The registry can still name the folder of a driver since replaced (Super Mario Odyssey #189):
  // the newest copy in the driver store.
  wchar_t root[MAX_PATH], pattern[MAX_PATH + 64], best[MAX_PATH + 64] = L"";
  FILETIME best_time = {};
  const UINT root_length = GetSystemDirectoryW(root, MAX_PATH);
  if (root_length && root_length < MAX_PATH - 64) {
    _snwprintf(pattern, MAX_PATH + 64, L"%ls\\DriverStore\\FileRepository\\nv*", root);
    WIN32_FIND_DATAW find;
    HANDLE handle = FindFirstFileW(pattern, &find);
    if (handle != INVALID_HANDLE_VALUE) {
      do {
        if (!(find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
          continue;
        }
        wchar_t candidate[MAX_PATH + 64];
        _snwprintf(candidate, MAX_PATH + 64, L"%ls\\DriverStore\\FileRepository\\%ls\\_nvngx.dll",
                   root, find.cFileName);
        WIN32_FILE_ATTRIBUTE_DATA attributes;
        if (GetFileAttributesExW(candidate, GetFileExInfoStandard, &attributes) &&
            CompareFileTime(&attributes.ftLastWriteTime, &best_time) > 0) {
          best_time = attributes.ftLastWriteTime;
          wcscpy(best, candidate);
        }
      } while (FindNextFileW(handle, &find));
      FindClose(handle);
    }
  }
  if (best[0]) {
    library = LoadLibraryExW(best, nullptr,
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  }
  return library;
}
#endif

void Load() {
#if REX_PLATFORM_WIN32
  if (!REXCVAR_GET(vulkan_ngx)) {
    return;
  }
  HMODULE library = LoadCore();
  if (!library) {
    REXLOG_INFO("NGX: no NVIDIA NGX core (not an NVIDIA driver, or too old): DLSS unavailable");
    return;
  }
  Api api;
  api.library = library;
#define REX_NGX_GET(member, name) \
  api.member = reinterpret_cast<decltype(api.member)>(GetProcAddress(library, "NVSDK_NGX_VULKAN_" name))
  REX_NGX_GET(init, "Init_Ext2");
  REX_NGX_GET(required_extensions, "RequiredExtensions");
  REX_NGX_GET(capabilities, "GetCapabilityParameters");
  REX_NGX_GET(destroy_parameters, "DestroyParameters");
  REX_NGX_GET(shutdown, "Shutdown1");
  REX_NGX_GET(allocate_parameters, "AllocateParameters");
  REX_NGX_GET(create_feature, "CreateFeature");
  REX_NGX_GET(evaluate_feature, "EvaluateFeature");
  REX_NGX_GET(release_feature, "ReleaseFeature");
#undef REX_NGX_GET
  unsigned instance_count = 0, device_count = 0;
  const char** instance_extensions = nullptr;
  const char** device_extensions = nullptr;
  if (!api.init || !api.required_extensions || !api.capabilities || !api.destroy_parameters ||
      !api.shutdown || !api.allocate_parameters || !api.create_feature || !api.evaluate_feature ||
      !api.release_feature ||
      api.required_extensions(&instance_count, &instance_extensions, &device_count,
                              &device_extensions) != 1) {
    REXLOG_WARN("NGX: the NVIDIA NGX core lacks the Vulkan entry points: DLSS unavailable");
    FreeLibrary(library);
    return;
  }
  for (unsigned i = 0; i < instance_count; ++i) {
    api.instance_extensions.emplace_back(instance_extensions[i]);
  }
  for (unsigned i = 0; i < device_count; ++i) {
    api.device_extensions.emplace_back(device_extensions[i]);
  }
  REXLOG_INFO("NGX: NVIDIA NGX core found ({} instance, {} device extensions requested)",
              instance_count, device_count);
  g_api = std::move(api);
#endif
}

}  // namespace

const Api* Get() {
  static std::once_flag once;
  std::call_once(once, [] {
    Load();
    g_loaded = g_api.library != nullptr;
  });
  return g_loaded ? &g_api : nullptr;
}

}  // namespace rex::ui::vulkan::ngx
