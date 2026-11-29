/* ARM64X loader stub for the gallium WGL OpenGL ICD.
 *
 * Windows on ARM runs native ARM64 processes and, under emulation, x64
 * processes (ARM64EC), and opengl32.dll in either loads the one ICD that the
 * display driver names in OpenGLDriverName.  No single DLL serves both, so
 * the ICD is built twice, for arm64 and arm64ec, and this stub is built for
 * both and linked as ARM64X: native callers run the arm64 copy, ARM64EC and
 * x64 callers the arm64ec copy.
 *
 * A pure forwarder DLL does not work: opengl32 resolves the Drv* entry points
 * with GetProcAddress, and a forwarded export is resolved through the default
 * DLL search path, which does not include the DriverStore directory the
 * payloads live in.  So each view loads its payload from the directory this
 * DLL lives in and calls through to it.
 *
 *    ARM64 native view --> <name>_arm64.dll  (arm64 build)
 *    EC view           --> <name>_ec.dll     (arm64ec build)
 *
 * WGL_PAYLOAD_BASE is the payload's base name, e.g. L"viogpu_gl".
 *
 * The prototypes are those of the WGL ICD interface (see
 * src/gallium/frontends/wgl).  The handles and table pointers are passed
 * through untouched, so they are declared as opaque here. */
#include <windows.h>

#ifndef WGL_PAYLOAD_BASE
#error define WGL_PAYLOAD_BASE (wide string) to the payload's base name
#endif

#ifdef _M_ARM64EC
#define PAYLOAD WGL_PAYLOAD_BASE L"_ec.dll"
#else
#define PAYLOAD WGL_PAYLOAD_BASE L"_arm64.dll"
#endif

typedef ULONG_PTR DHGLRC_;

#define WGL_ENTRY_POINTS(X)                                                                        \
   X(BOOL, DrvCopyContext, (DHGLRC_ a, DHGLRC_ b, UINT c), (a, b, c), FALSE)                       \
   X(DHGLRC_, DrvCreateContext, (HDC a), (a), 0)                                                    \
   X(DHGLRC_, DrvCreateLayerContext, (HDC a, INT b), (a, b), 0)                                     \
   X(BOOL, DrvDeleteContext, (DHGLRC_ a), (a), FALSE)                                               \
   X(BOOL, DrvDescribeLayerPlane, (HDC a, INT b, INT c, UINT d, void *e), (a, b, c, d, e), FALSE)  \
   X(LONG, DrvDescribePixelFormat, (HDC a, INT b, ULONG c, void *d), (a, b, c, d), 0)              \
   X(int, DrvGetLayerPaletteEntries, (HDC a, INT b, INT c, INT d, COLORREF *e), (a, b, c, d, e), 0) \
   X(PROC, DrvGetProcAddress, (LPCSTR a), (a), NULL)                                                \
   X(BOOL, DrvPresentBuffers, (HDC a, void *b), (a, b), FALSE)                                      \
   X(BOOL, DrvRealizeLayerPalette, (HDC a, INT b, BOOL c), (a, b, c), FALSE)                        \
   X(BOOL, DrvReleaseContext, (DHGLRC_ a), (a), FALSE)                                              \
   X(void *, DrvSetContext, (HDC a, DHGLRC_ b, void *c), (a, b, c), NULL)                           \
   X(int, DrvSetLayerPaletteEntries, (HDC a, INT b, INT c, INT d, const COLORREF *e), (a, b, c, d, e), 0) \
   X(BOOL, DrvSetPixelFormat, (HDC a, LONG b), (a, b), FALSE)                                       \
   X(BOOL, DrvShareLists, (DHGLRC_ a, DHGLRC_ b), (a, b), FALSE)                                    \
   X(BOOL, DrvSwapBuffers, (HDC a), (a), FALSE)                                                     \
   X(BOOL, DrvSwapLayerBuffers, (HDC a, UINT b), (a, b), FALSE)                                     \
   X(BOOL, DrvValidateVersion, (ULONG a), (a), FALSE)

/* DrvSetCallbackProcs returns nothing, so it is spelled out below. */
typedef void (WINAPI *PFN_DrvSetCallbackProcs)(INT, PROC *);

#define DECLARE_POINTER(ret, name, params, args, fail) \
   typedef ret (WINAPI *PFN_##name) params;            \
   static PFN_##name p_##name;
WGL_ENTRY_POINTS(DECLARE_POINTER)
static PFN_DrvSetCallbackProcs p_DrvSetCallbackProcs;

static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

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
#define RESOLVE(ret, name, params, args, fail) \
   p_##name = (PFN_##name)(void *)GetProcAddress(m, #name);
   WGL_ENTRY_POINTS(RESOLVE)
   p_DrvSetCallbackProcs = (PFN_DrvSetCallbackProcs)(void *)GetProcAddress(m, "DrvSetCallbackProcs");
   return TRUE;
}

static void
ensure_loaded(void)
{
   InitOnceExecuteOnce(&once, load_payload, NULL, NULL);
}

/* Without the payload every entry point fails, so opengl32 finds no
 * accelerated pixel format and an application gets Microsoft's generic
 * implementation, as it would with no ICD at all. */
#define DEFINE_EXPORT(ret, name, params, args, fail) \
   __declspec(dllexport) ret WINAPI name params      \
   {                                                 \
      ensure_loaded();                               \
      return p_##name ? p_##name args : fail;        \
   }
WGL_ENTRY_POINTS(DEFINE_EXPORT)

__declspec(dllexport) void WINAPI
DrvSetCallbackProcs(INT nProcs, PROC *pProcs)
{
   ensure_loaded();
   if (p_DrvSetCallbackProcs)
      p_DrvSetCallbackProcs(nProcs, pProcs);
}
