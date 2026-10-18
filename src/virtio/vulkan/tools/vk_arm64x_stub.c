/* The Vulkan loader uses GetProcAddress. Forwarded exports search the default
 * DLL path, which omits the DriverStore directory. Build ARM64 and ARM64EC
 * views of this stub into one ARM64X DLL and load each payload relative to
 * the stub. */
#include <windows.h>
#include <stdint.h>

#ifdef _M_ARM64EC
#define PAYLOAD L"vulkan_virtio_ec.dll"
#else
#define PAYLOAD L"vulkan_virtio_arm64.dll"
#endif

typedef int32_t (*PFN_negotiate)(uint32_t *);
typedef void *(*PFN_gipa)(void *, const char *);

static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static PFN_negotiate p_negotiate;
static PFN_gipa p_gipa;
static PFN_gipa p_gpdpa;

static BOOL CALLBACK
load_payload(PINIT_ONCE o, PVOID param, PVOID *ctx)
{
   (void)o; (void)param; (void)ctx;
   HMODULE self = NULL;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(void *)&load_payload, &self))
      return TRUE;
   WCHAR path[MAX_PATH + 64];
   DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
   if (!n || n >= MAX_PATH)
      return TRUE;
   while (n && path[n - 1] != L'\\' && path[n - 1] != L'/')
      n--;
   lstrcpyW(path + n, PAYLOAD);
   HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
   if (!m)
      return TRUE;
   p_negotiate = (PFN_negotiate)(void *)GetProcAddress(m, "vk_icdNegotiateLoaderICDInterfaceVersion");
   p_gipa = (PFN_gipa)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr");
   p_gpdpa = (PFN_gipa)(void *)GetProcAddress(m, "vk_icdGetPhysicalDeviceProcAddr");
   return TRUE;
}

static void
ensure_loaded(void)
{
   InitOnceExecuteOnce(&once, load_payload, NULL, NULL);
}

__declspec(dllexport) int32_t
vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
   ensure_loaded();
   /* VK_ERROR_INCOMPATIBLE_DRIVER when the payload is missing */
   return p_negotiate ? p_negotiate(version) : -9;
}

__declspec(dllexport) void *
vk_icdGetInstanceProcAddr(void *instance, const char *name)
{
   ensure_loaded();
   return p_gipa ? p_gipa(instance, name) : NULL;
}

__declspec(dllexport) void *
vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *name)
{
   ensure_loaded();
   return p_gpdpa ? p_gpdpa(instance, name) : NULL;
}
