/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Triton's kernel plumbing on the D3D runtime's device, through util/wddm on
 * the runtime's callbacks: residency of the allocations the driver makes,
 * and the private data of a texture that is shared or presented.
 *
 * The device's virtio context belongs to the Neptune transport, which runs on
 * the same runtime device (npt_d3d11_create_device_ddi), so there is nothing
 * to initialise here.
 *
 * Include after the d3dumddi.h family (winsys/tritonDevice.h does).
 */

#ifndef TRITON_KM_H_INCLUDED
#define TRITON_KM_H_INCLUDED

#include <stddef.h>

#include "virtio/wddm/wddm_virtgpu.h"
#include "npt_wddm.h"
#include "tritonNeptuneKm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TRITON_KM {
    /* Handed to the Neptune transport as well; lives as long as the device. */
    struct npt_wddm_runtime        Runtime;
    /* The transport's kernel connection on the runtime device and the
     * device's paging queue (npt_device_wddm, npt_device_paging_queue): the
     * device has one, as upstream's drivers do.  Set by tritonKmAttach once
     * the transport's device exists, cleared by tritonKmDestroy, which comes
     * before the transport's device is let go. */
    struct wddm_device            *pWddm;
    struct wddm_paging_queue      *pPaging;
    /* Runtime.callbacks.pAdapterCallbacks points here, for the device's
     * lifetime. */
    D3DDDI_ADAPTERCALLBACKS        AdapterCallbacks;
} TRITON_KM;

void    tritonKmInit(TRITON_KM *km, HANDLE hRTAdapter, HANDLE hRTDevice,
                     const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks,
                     const D3DDDI_DEVICECALLBACKS *pCallbacks);
/* The transport's device is up: take its connection.  FALSE when it has
 * none, which is no device the driver can run on. */
BOOL    tritonKmAttach(TRITON_KM *km, struct npt_device *dev);
/* The paging queue goes, with the residency it granted, and the connection
 * is let go of. */
void    tritonKmDestroy(TRITON_KM *km);

/* Make an allocation the driver created resident (a blt-model present of an
 * allocation that is not removes the device). */
void    tritonKmRequestResidency(TRITON_KM *km, D3DKMT_HANDLE hAllocation);

/* The D3D11 description of a texture being exported as a shared blob. */
typedef struct TRITON_KM_SHARED_DESC {
    UINT64       Width;
    UINT         Height;
    UINT         MipLevels;
    UINT         ArraySize;
    DXGI_FORMAT  Format;         /* host format the texture was created with */
    UINT         SampleCount;
    BOOL         Is2D;
    UINT         Usage;          /* D3D11_USAGE */
    UINT         BindFlags;      /* D3D11_BIND_* */
    UINT         CpuAccessFlags;
    UINT         MiscFlags;      /* D3D11_RESOURCE_MISC_* */
    /* The app made it to be shared (MISC_SHARED), not to be presented:
     * a keyed mutex may go with it (TRITON_ALLOC_APP_SHARED). */
    BOOL         AppShared;
} TRITON_KM_SHARED_DESC;

#define TRITON_ALLOC_MAGIC 0x4e525454u /* "TTRN" */

/* TRITON_ALLOC_PRIVATE.Flags.  PRIMARY: a flippable scanout primary.
 * APP_SHARED: the app made the texture to be shared (D3D10_DDI_RESOURCE_
 * MISC_SHARED without D3D10_DDI_BIND_PRESENT), so a keyed mutex may go
 * with it, which the runtime acquires by holding the kernel queues of
 * whichever device opens it (npt_device_order_shared).  MiscFlags cannot
 * say so: the driver shares every buffer made to be presented, and its
 * companion, with D3D11_RESOURCE_MISC_SHARED too; D3D12 has no keyed
 * mutex, and sets only PRIMARY. */
#define TRITON_ALLOC_PRIMARY    0x1u
#define TRITON_ALLOC_APP_SHARED 0x2u

/* Private data of an allocation Triton creates for a shared or presentable
 * texture.  The kernel driver reads its own part, which comes first, and
 * writes the resource id into it; the rest travels with the allocation to
 * whichever process opens it and describes the texture to build there. */
#pragma pack(push, 1)
typedef struct TRITON_ALLOC_PRIVATE {
    VIRTIO_WDDM_CreateAllocation Kmd;

    UINT32 Magic;
    UINT32 Size;
    UINT32 Width;
    UINT32 Height;
    UINT32 MipLevels;
    UINT32 ArraySize;
    UINT32 Format;           /* DXGI_FORMAT */
    UINT32 SampleCount;
    UINT32 Usage;            /* D3D11_USAGE */
    UINT32 BindFlags;
    UINT32 CpuAccessFlags;
    UINT32 MiscFlags;
    UINT32 TextureLayout;    /* D3D11_TEXTURE_LAYOUT */
    UINT32 Flags;            /* TRITON_ALLOC_* */
    UINT64 ExportSize;       /* the host's size of the texture; Kmd's blob size is page-rounded */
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
_Static_assert(offsetof(TRITON_ALLOC_PRIVATE, Magic) ==
                  sizeof(VIRTIO_WDDM_CreateAllocation),
               "Triton's private data follows the kernel driver's part");


#ifdef __cplusplus
}
#endif

#endif /* TRITON_KM_H_INCLUDED */
