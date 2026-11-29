/**
 * @file HydraHookD3D12Readback.h
 * @brief Nonblocking D3D12 swap-chain frame readback.
 */
#pragma once

#ifndef HYDRAHOOK_NO_D3D12

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include "HydraHookCore.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Opaque readback session bound to a buffer description and direct command queue. */
typedef struct _HYDRAHOOK_D3D12_READBACK* PHYDRAHOOK_D3D12_READBACK;

/**
 * @brief CPU-owned frame. Initialize to zero before polling.
 *
 * Rows are tightly packed in the native DXGI format. Release the frame with
 * HydraHookD3D12ReadbackReleaseFrame before reusing this structure.
 */
typedef struct _HYDRAHOOK_D3D12_READBACK_FRAME
{
    UINT Width;
    UINT Height;
    UINT RowPitch;
    DXGI_FORMAT Format;
    UINT64 Id;
    LONGLONG TimestampQpc; /**< QueryPerformanceCounter tick at submission. */
    const BYTE* Pixels;    /**< RowPitch * Height bytes, valid until frame release. */
} HYDRAHOOK_D3D12_READBACK_FRAME;

/**
 * @brief Allocates readback buffers on a single-node D3D12 device.
 *
 * Call outside the Present hot path. Supported formats are RGBA8, BGRA8,
 * RGB10A2, and RGBA16 float.
 * @param Queue Direct queue to which this session is bound.
 * @param SourceDesc Description of the source buffer, copied during creation.
 * @param Readback Receives the new session or NULL on failure.
 */
HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackCreate(
    _In_ ID3D12CommandQueue* Queue,
    _In_ const D3D12_RESOURCE_DESC* SourceDesc,
    _Outptr_result_maybenull_ PHYDRAHOOK_D3D12_READBACK* Readback
);

/**
 * @brief Allocates readback buffers for a rectangle of the source buffer.
 *
 * SourceRect uses source pixel coordinates, with an exclusive right and bottom.
 * It must be nonempty and fit inside SourceDesc. TrySubmit still receives the
 * entire source buffer and the actual queue. TryReadLatest returns tightly packed
 * rows for just the rectangle. The caller supplies the origin when interpreting pixels.
 * @param Queue Direct queue to which this session is bound.
 * @param SourceDesc Description of the full source buffer.
 * @param SourceRect Nonempty source rectangle, copied during creation.
 * @param Readback Receives the new session or NULL on failure.
 */
HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackCreateRegion(
    _In_ ID3D12CommandQueue* Queue,
    _In_ const D3D12_RESOURCE_DESC* SourceDesc,
    _In_ const RECT* SourceRect,
    _Outptr_result_maybenull_ PHYDRAHOOK_D3D12_READBACK* Readback
);

/**
 * @brief Submits a copy of the current back buffer without waiting for the GPU.
 *
 * Call before drawing overlays, with the buffer in PRESENT state. Supply the
 * actual current buffer's queue, for example from the verified queue accessor.
 * Source must match the session description and device. The session retains each
 * submitted buffer until its GPU copy completes. Older completed ring slots may
 * be reused on the next submit; the newest completed frame stays readable until
 * the worker polls. It does not retain a swap chain.
 * S_FALSE means the queue differs or the readback is busy. The caller controls
 * capture cadence. Do not call for DXGI_PRESENT_TEST.
 */
HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTrySubmit(
    _In_ PHYDRAHOOK_D3D12_READBACK Readback,
    _In_ ID3D12Resource* Source,
    _In_ ID3D12CommandQueue* CurrentQueue
);

/**
 * @brief Copies the newest completed frame to CPU-owned memory on a consumer thread.
 *
 * Older completed frames are discarded. S_FALSE leaves Frame unchanged when
 * no result is ready or the session is busy. Release a prior frame before polling.
 * A returned frame may outlive the readback session.
 */
HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTryReadLatest(
    _In_ PHYDRAHOOK_D3D12_READBACK Readback,
    _Inout_ HYDRAHOOK_D3D12_READBACK_FRAME* Frame
);

/** @brief Releases a frame returned by HydraHookD3D12ReadbackTryReadLatest and zeros it. */
HYDRAHOOK_API void HydraHookD3D12ReadbackReleaseFrame(
    _Inout_ HYDRAHOOK_D3D12_READBACK_FRAME* Frame
);

/**
 * @brief Drains outstanding copies and destroys the session before resize or unload.
 *
 * Quiesce both submit and poll before calling. Use a zero timeout to poll for
 * completion or retry from a worker with a bounded timeout. Never call under
 * the loader lock. On failure the handle remains valid for another drain attempt.
 * A NULL session is a no-op. On success the handle is set to NULL.
 */
HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackDestroy(
    _Inout_ PHYDRAHOOK_D3D12_READBACK* Readback,
    _In_ DWORD TimeoutMs
);

#ifdef __cplusplus
}
#endif

#endif
