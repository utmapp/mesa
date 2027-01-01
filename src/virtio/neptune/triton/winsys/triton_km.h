/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Submit kernel operations through util/wddm using the runtime's device.
 */

#ifndef TRITON_KM_H_INCLUDED
#define TRITON_KM_H_INCLUDED

#include <stddef.h>

#include "virtio/wddm/wddm_virtgpu.h"
#include "npt_wddm.h"
#include "triton_neptune_km.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TRITON_KM {
    /* Handed to the Neptune transport as well; lives as long as the device. */
    struct npt_wddm_runtime        runtime;
    /* The transport's kernel connection on the runtime device and the
     * device's paging queue (npt_device_wddm, npt_device_paging_queue): the
     * device has one, as upstream's drivers do.  Set by triton_km_attach once
     * the transport's device exists, cleared by triton_km_destroy, which comes
     * before the transport's device is let go. */
    struct wddm_device            *wddm;
    struct wddm_paging_queue      *paging;
    /* runtime.callbacks.pAdapterCallbacks points here, for the device's
     * lifetime. */
    D3DDDI_ADAPTERCALLBACKS        adapter_callbacks;
} TRITON_KM;

void    triton_km_init(TRITON_KM *km, HANDLE rt_adapter, HANDLE rt_device,
                       const D3DDDI_ADAPTERCALLBACKS *adapter_callbacks,
                       const D3DDDI_DEVICECALLBACKS *callbacks);
/* The transport's device is up: take its connection.  FALSE when it has
 * none, which is no device the driver can run on. */
BOOL    triton_km_attach(TRITON_KM *km, struct npt_device *dev);
/* The paging queue goes, with the residency it granted, and the connection
 * is let go of. */
void    triton_km_destroy(TRITON_KM *km);

/* Make an allocation the driver created resident (a blt-model present of an
 * allocation that is not removes the device). */
void    triton_km_request_residency(TRITON_KM *km, D3DKMT_HANDLE allocation);

/* The D3D11 description of a texture being exported as a shared blob. */
typedef struct TRITON_KM_SHARED_DESC {
    UINT64       width;
    UINT         height;
    UINT         mip_levels;
    UINT         array_size;
    DXGI_FORMAT  format;         /* host format the texture was created with */
    UINT         sample_count;
    BOOL         is_2d;
    UINT         usage;          /* D3D11_USAGE */
    UINT         bind_flags;     /* D3D11_BIND_* */
    UINT         cpu_access_flags;
    UINT         misc_flags;      /* D3D11_RESOURCE_MISC_* */
    /* The app made it to be shared (MISC_SHARED), not to be presented:
     * a keyed mutex may go with it (TRITON_ALLOC_APP_SHARED). */
    BOOL         app_shared;
} TRITON_KM_SHARED_DESC;

#define TRITON_ALLOC_MAGIC 0x4e525454u /* "TTRN" */

/* PRIMARY marks a flippable allocation. APP_SHARED marks an application
 * request to share a non-present texture, which can involve a keyed mutex.
 * The host resource flags cannot distinguish that case because presentation
 * buffers and their companions also require shared storage. */
#define TRITON_ALLOC_PRIMARY    0x1u
#define TRITON_ALLOC_APP_SHARED 0x2u

/* Put the kernel allocation exchange first. The driver writes the virtio
 * resource ID there. The remaining fields describe the texture to processes
 * opening the shared allocation. */
#pragma pack(push, 1)
typedef struct TRITON_ALLOC_PRIVATE {
    VIRTIO_WDDM_CreateAllocation kmd;

    UINT32 magic;
    UINT32 size;
    UINT32 width;
    UINT32 height;
    UINT32 mip_levels;
    UINT32 array_size;
    UINT32 format;           /* DXGI_FORMAT */
    UINT32 sample_count;
    UINT32 usage;            /* D3D11_USAGE */
    UINT32 bind_flags;
    UINT32 cpu_access_flags;
    UINT32 misc_flags;
    UINT32 texture_layout;   /* D3D11_TEXTURE_LAYOUT */
    UINT32 flags;            /* TRITON_ALLOC_* */
    UINT64 export_size;      /* the host's size of the texture; kmd's blob size is page-rounded */
} TRITON_ALLOC_PRIVATE;
#pragma pack(pop)

/* The kernel driver's part is its CreateAllocation (uapi.rs), 168 bytes,
 * and Triton's follows it with nothing between: the kernel driver reads
 * and writes its own part by that size. */
_Static_assert(sizeof(VIRTIO_WDDM_CreateAllocation) == 168,
               "the kernel driver's CreateAllocation is 168 bytes");
/* Where the kernel driver writes the resource id an open reads back. */
_Static_assert(offsetof(VIRTIO_WDDM_CreateAllocation, res_id) == 56,
               "the kernel driver's CreateAllocation.res_id is at 56");
_Static_assert(offsetof(TRITON_ALLOC_PRIVATE, magic) ==
                  sizeof(VIRTIO_WDDM_CreateAllocation),
               "Triton's private data follows the kernel driver's part");


#ifdef __cplusplus
}
#endif

#endif /* TRITON_KM_H_INCLUDED */
