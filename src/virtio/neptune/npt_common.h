/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Shared guest helpers for thread-local state, initialization, allocation and
 * logging.
 */

#ifndef NPT_COMMON_H
#define NPT_COMMON_H

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <stdatomic.h>

#if defined(_MSC_VER)
#define NPT_TLS __declspec(thread)
#else
#define NPT_TLS __thread
#endif

#include "c11/threads.h"
#include "util/bitscan.h"
#include "util/macros.h"

#if defined(_WIN32)
#include <windows.h>
/* Wait up to ms milliseconds and return thrd_timedout on expiry. */
static inline int npt_cnd_wait_ms(cnd_t *c, mtx_t *m, unsigned ms) {
   if (SleepConditionVariableCS((PCONDITION_VARIABLE)c, (PCRITICAL_SECTION)m, ms))
      return thrd_success;
   return GetLastError() == ERROR_TIMEOUT ? thrd_timedout : thrd_error;
}
/* Windows fiber-local storage runs destructors even for threads created
 * before DLL load and for all threads when the key is deleted. */
typedef DWORD npt_tss_t;
/* FLS callbacks are stdcall on x86. */
#define NPT_TSS_DTOR WINAPI
static inline int npt_tss_create(npt_tss_t *key, void (NPT_TSS_DTOR *dtor)(void *)) {
   *key = FlsAlloc(dtor);
   return (*key == FLS_OUT_OF_INDEXES) ? thrd_error : thrd_success;
}
static inline int npt_tss_set(npt_tss_t key, void *value) {
   return FlsSetValue(key, value) ? thrd_success : thrd_error;
}
static inline void *npt_tss_get(npt_tss_t key) { return FlsGetValue(key); }
static inline void npt_tss_delete(npt_tss_t key) { FlsFree(key); }
/* A handle that tells other threads when this one has exited. DeleteFiber can
 * run the TSS destructor of a running thread, or run it long after the thread
 * has exited. */
typedef HANDLE npt_thread_ref;
static inline npt_thread_ref npt_thread_ref_self(void) {
   HANDLE thread;
   return DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                          GetCurrentProcess(), &thread, SYNCHRONIZE, FALSE, 0)
             ? thread : NULL;
}
static inline bool npt_thread_ref_exited(npt_thread_ref thread) {
   return thread && WaitForSingleObject(thread, 0) == WAIT_OBJECT_0;
}
static inline void npt_thread_ref_close(npt_thread_ref thread) {
   if (thread)
      CloseHandle(thread);
}
/* Sleep for about `us` microseconds, at least 1 ms (npt_wait_win32.c). */
void npt_relax_sleep_us(unsigned us);
/* Return the calling thread's event and timer to the list in
 * npt_wait_win32.c. A TSS destructor that may wait calls this last, because
 * the destructor that returns them may already have run on this thread. */
void npt_thread_waits_release(void);
/* Close the events and timers of all threads when FreeLibrary unloads this
 * library. No thread may wait afterwards, and no device may be left whose host
 * could still signal an event. */
void npt_thread_waits_unload(void);
#else
#include <time.h>
typedef tss_t npt_tss_t;
#define NPT_TSS_DTOR
#define npt_tss_create tss_create
#define npt_tss_set tss_set
#define npt_tss_get tss_get
#define npt_tss_delete tss_delete
/* Without fibers, the TSS destructor runs exactly when the thread exits. */
typedef void *npt_thread_ref;
static inline npt_thread_ref npt_thread_ref_self(void) { return NULL; }
static inline bool npt_thread_ref_exited(npt_thread_ref thread) { return false; }
static inline void npt_thread_ref_close(npt_thread_ref thread) {}
/* Wait up to ms milliseconds and return thrd_timedout on expiry. */
static inline int npt_cnd_wait_ms(cnd_t *c, mtx_t *m, unsigned ms) {
   struct timespec ts;
   timespec_get(&ts, TIME_UTC);
   ts.tv_sec += ms / 1000u;
   ts.tv_nsec += (long)(ms % 1000u) * 1000000l;
   if (ts.tv_nsec >= 1000000000l) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000l;
   }
   return cnd_timedwait(c, m, &ts);
}
#include "util/os_misc.h"
#include "util/u_math.h"
#include <time.h>
static inline void npt_relax_sleep_us(unsigned us) {
   const struct timespec ts = {
      .tv_sec = us / 1000000u,
      .tv_nsec = (us % 1000000u) * 1000u,
   };
   nanosleep(&ts, NULL);
}
static inline void npt_thread_waits_release(void) {}
#endif

#include "util/list.h"

#ifdef VIRTGPU_DRM_CAPSET_NEPTUNE
#define NPT_CAPSET_ID VIRTGPU_DRM_CAPSET_NEPTUNE
#else
#define NPT_CAPSET_ID 7
#endif

struct npt_capset {
   uint32_t wire_format_version;
   /* A clear capability bit means unsupported, including on hosts that zero
    * this field. */
   uint32_t caps_flags;
   /* Backend ID per API, or zero if unspecified. See npt_workaround.h. */
   uint32_t backend_d3d11;
   uint32_t backend_d3d12;
   /* Byte length of the npt_capset_d3d_entry list following this header. Zero
    * indicates no cached queries. */
   uint32_t d3d_caps_size;
   uint32_t pad[10];
};

/* Fail D3D12 device creation locally when the host lacks D3D12 so
 * applications can fall back to D3D11. */
#define NPT_CAPSET_CAP_D3D12 (1u << 0)

/* Match neptune_hw.h on the host and TRITON_HOSTCAP_* in the adapter queries.
 * A clear bit indicates an unsupported feature. */
#define NPT_CAPSET_CAP_TBDR                      (1u << 1)
/* Bit 2 is reserved. */
#define NPT_CAPSET_CAP_EXTENDED_RESOURCE_SHARING (1u << 3)
#define NPT_CAPSET_CAP_MAP_DEFAULT_BUFFERS       (1u << 4)
#define NPT_CAPSET_CAP_SHADER_CACHE              (1u << 5)
/* The D3D12 backend accepts DXIL containers directly. */
#define NPT_CAPSET_CAP_DXIL                      (1u << 6)
/* The D3D11 backend can use guest shared memory as backing for dynamic
 * buffers. */
#define NPT_CAPSET_CAP_D3D11_EXTERNAL_BUFFERS    (1u << 7)

/* The D3D11 backend supports ForcedSampleCount on single-sample targets. */
#define NPT_CAPSET_CAP_D3D11_TIR                 (1u << 8)
/* The host accepts both D3D11 and D3D12 fences in gate waits. */
#define NPT_CAPSET_CAP_GATE_D3D11                (1u << 9)
/* The host supports fenced ring submissions through
 * NPT_TRANSPORT_RING_SUBMIT. */
#define NPT_CAPSET_CAP_RING_SUBMIT               (1u << 10)

#ifdef __WINE__
void npt_log_impl(const char *fmt, ...);
#define npt_log(fmt, ...) npt_log_impl("neptune: " fmt "\n", ##__VA_ARGS__)
#define npt_debug(fmt, ...) npt_log_impl("neptune: " fmt "\n", ##__VA_ARGS__)
#else
#define npt_log(fmt, ...)                                                    \
   fprintf(stderr, "neptune: " fmt "\n", ##__VA_ARGS__)
#ifdef NDEBUG
#define npt_debug(fmt, ...) ((void)0)
#else
#define npt_debug(fmt, ...)                                                  \
   fprintf(stderr, "neptune: " fmt "\n", ##__VA_ARGS__)
#endif
#endif

static inline void *
npt_alloc(size_t size)
{
   void *ptr = calloc(1, size);
   if (!ptr)
      npt_log("out of memory");
   return ptr;
}

/*
 * One-time init via a 3-state atomic ladder (0=uninit, 1=in-progress,
 * 2=done).  MinGW PE doesn't ship <threads.h>, so we can't use call_once.
 * init_expr must not return out of the macro.
 */
#define NPT_CALL_ONCE(state, init_expr)                                      \
   do {                                                                      \
      int _npt_once_cur =                                                    \
         atomic_load_explicit(&(state), memory_order_acquire);               \
      if (_npt_once_cur != 2) {                                              \
         int _npt_once_expected = 0;                                         \
         if (_npt_once_cur == 0 &&                                           \
             atomic_compare_exchange_strong(&(state),                        \
                                            &_npt_once_expected, 1)) {       \
            init_expr;                                                       \
            atomic_store_explicit(&(state), 2, memory_order_release);        \
         } else {                                                            \
            while (atomic_load_explicit(&(state),                            \
                                        memory_order_acquire) != 2)          \
               thrd_yield();                                                 \
         }                                                                   \
      }                                                                      \
   } while (0)

typedef uint64_t npt_object_id;

#if defined(__WINE__)
#include <windows.h>
#include <winternl.h>
typedef UINT64 npt_unixlib_handle_t;
extern npt_unixlib_handle_t g_npt_unix_handle;
extern NTSTATUS (WINAPI *g_npt_unix_call_dispatcher)(
   npt_unixlib_handle_t, unsigned int, void *);
int npt_unixlib_ensure_init(void);
NTSTATUS npt_wine_unix_call(unsigned int code, void *args);
#endif

#endif /* NPT_COMMON_H */
