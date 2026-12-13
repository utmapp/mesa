/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI descriptor heaps.  Descriptor handles are
 * host values passed through verbatim -- pfnCreateDescriptorHeap forwards
 * to the inner Neptune ID3D12Device, the heap-start handles and increment
 * come from the host (cached guest-side by npt_overrides_d3d12_device.c),
 * and every DestDescriptor.ptr the runtime hands us later is forwarded
 * unchanged.
 *
 * ABI note: the DDI heap-start getters return an 8-byte POD by value
 * (free-function ABI: RAX).  The inner COM methods return the same struct
 * through the C binding's explicit RetVal pointer (member-function ABI) --
 * call through lpVtbl with the two-arg shape, which is also how
 * npt_overrides_d3d12_device.c implements them.
 */

#include "tritonCore12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

/* D3D12DDI_DESCRIPTOR_HEAP_TYPE and D3D12_DESCRIPTOR_HEAP_TYPE agree
 * (CBV_SRV_UAV=0, SAMPLER=1, RTV=2, DSV=3). */

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
t12GetCPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE hDevice,
                                      D3D12DDI_HDESCRIPTORHEAP hDescriptorHeap)
{
    D3D12DDI_CPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)hDescriptorHeap.pDrvPrivate;
    (void)hDevice;
    out.ptr = 0;
    if (h && h->pHeap) {
        D3D12_CPU_DESCRIPTOR_HANDLE api;
        h->pHeap->lpVtbl->GetCPUDescriptorHandleForHeapStart(h->pHeap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
t12GetGPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE hDevice,
                                      D3D12DDI_HDESCRIPTORHEAP hDescriptorHeap)
{
    D3D12DDI_GPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)hDescriptorHeap.pDrvPrivate;
    (void)hDevice;
    out.ptr = 0;
    if (h && h->pHeap) {
        D3D12_GPU_DESCRIPTOR_HANDLE api;
        h->pHeap->lpVtbl->GetGPUDescriptorHandleForHeapStart(h->pHeap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

/* ---------- view creates (RTV first; the rest as probes demand) ---------- */

VOID APIENTRY
t12CreateRenderTargetView(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *pArgs,
                          D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;

    /* DestDescriptor.ptr is the HOST cpu-descriptor value the runtime
     * computed from our heap-start + host increment: pass verbatim. */
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_RENDER_TARGET_VIEW_DESC vd;
    convert_RENDER_TARGET_VIEW_DESC(pArgs, r, &vd);
    /* A NULL resource is a null view, which is how an app clears a heap
     * slot.  It must still be written: skipping it leaves the slot naming
     * whatever it named before, which may since have been destroyed. */
    ID3D12Device14_CreateRenderTargetView(p->pDev, r ? r->pResource : NULL,
                                        &vd, dst);
}


/* ---------- remaining view creates (P6) ---------- */

VOID APIENTRY
t12CreateShaderResourceView(D3D12DDI_HDEVICE hDevice,
                            const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *pArgs,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_SHADER_RESOURCE_VIEW_DESC vd;
    convert_SHADER_RESOURCE_VIEW_DESC(pArgs, r, &vd);
    ID3D12Device14_CreateShaderResourceView(
        p->pDev, r ? r->pResource : NULL, &vd, dst);
}

VOID APIENTRY
t12CreateConstantBufferView(D3D12DDI_HDEVICE hDevice,
                            const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *pDesc,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    if (!pDesc)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;
    D3D12_CONSTANT_BUFFER_VIEW_DESC vd;
    vd.BufferLocation = pDesc->BufferLocation; /* host VA, verbatim */
    vd.SizeInBytes = pDesc->SizeInBytes;
    ID3D12Device14_CreateConstantBufferView(p->pDev, &vd, dst);
}

VOID APIENTRY
t12CreateUnorderedAccessView(D3D12DDI_HDEVICE hDevice,
                             const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *pArgs,
                             D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    ID3D12Resource *counter = NULL;
    D3D12_UNORDERED_ACCESS_VIEW_DESC vd;
    convert_UNORDERED_ACCESS_VIEW_DESC(pArgs, r, &vd);
    if (pArgs->ResourceDimension == D3D12DDI_RD_BUFFER) {
        TRITON12_RESOURCE_CORE *c =
            (TRITON12_RESOURCE_CORE *)pArgs->Buffer.hDrvCounterResource.pDrvPrivate;
        counter = (c && c->pResource) ? c->pResource : NULL;
    }
    ID3D12Device14_CreateUnorderedAccessView(
        p->pDev, r ? r->pResource : NULL, counter, &vd, dst);
}

VOID APIENTRY
t12CreateDepthStencilView(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *pArgs,
                          D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_DEPTH_STENCIL_VIEW_DESC vd;
    convert_DEPTH_STENCIL_VIEW_DESC(pArgs, r, &vd);
    /* NULL resource is a null view, as for render targets above. */
    ID3D12Device14_CreateDepthStencilView(p->pDev, r ? r->pResource : NULL,
                                        &vd, dst);
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
t12CheckResourceVirtualAddress(D3D12DDI_HDEVICE hDevice,
                               D3D12DDI_HRESOURCE hResource)
{
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)hResource.pDrvPrivate;
    (void)hDevice;
    if (!r || !r->pResource)
        return 0;
    /* Host VAs pass through verbatim.  Cached because the wrapper call
     * is a wire round trip. */
    if (!r->GpuVa)
        r->GpuVa = ID3D12Resource_GetGPUVirtualAddress(r->pResource);
    return r->GpuVa;
}

