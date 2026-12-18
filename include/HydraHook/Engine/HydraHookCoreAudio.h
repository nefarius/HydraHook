/**
 * @file HydraHookCoreAudio.h
 * @brief Core Audio (IAudioRenderClient) hook callbacks.
 *
 * Defines event callbacks for GetBuffer and ReleaseBuffer. Use
 * HydraHookEngineSetARCEventCallbacks to register.
 *
 * @copyright MIT License (c) 2018-2026 Benjamin Höglinger-Stelzer
 */

/*
MIT License

Copyright (c) 2018-2026 Benjamin Höglinger-Stelzer

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/


#ifndef HydraHookCoreAudio_h__
#define HydraHookCoreAudio_h__

#include "HydraHookCore.h"
#include <Audioclient.h>

/** Interleaved sample representation. PCM8 is unsigned; wider PCM is signed. */
typedef enum _HYDRAHOOK_ARC_SAMPLE_FORMAT
{
    HydraHookArcUnknown,
    HydraHookArcFloat32,
    HydraHookArcPcm16,
    HydraHookArcPcm24,
    HydraHookArcPcm32,
    HydraHookArcPcm8
} HYDRAHOOK_ARC_SAMPLE_FORMAT;

/** Snapshot of a render stream or the probed default endpoint (display only). */
typedef struct _HYDRAHOOK_ARC_FORMAT
{
    SIZE_T Size;                          /**< Set by HYDRAHOOK_ARC_FORMAT_INIT. */
    UINT32 SampleRate;                    /**< Frames per second. */
    UINT32 Channels;                      /**< Samples per frame. */
    UINT32 BitsPerSample;                 /**< Container width. */
    UINT32 ValidBitsPerSample;            /**< Significant bits in each container. */
    UINT32 BlockAlign;                    /**< Bytes per frame. */
    UINT32 ChannelMask;                   /**< Speaker positions, zero if unspecified. */
    HYDRAHOOK_ARC_SAMPLE_FORMAT SampleFormat; /**< Sample encoding. */
    AUDCLNT_SHAREMODE ShareMode;           /**< WASAPI sharing mode for exact streams. */
    UINT32 StreamFlags;                   /**< Original initialization flags, zero when recovered (unavailable). */
    BOOL IsExact;                         /**< FALSE forbids using this layout to access buffers. */
    UINT64 StreamId;                      /**< Stream generation, zero for fallback. */
    UINT64 PacketId;                      /**< Nonzero only during a tracked post-GetBuffer or matching pre-ReleaseBuffer. */
} HYDRAHOOK_ARC_FORMAT, *PHYDRAHOOK_ARC_FORMAT;

/** Initialize before querying a format. */
VOID FORCEINLINE HYDRAHOOK_ARC_FORMAT_INIT(_Out_ PHYDRAHOOK_ARC_FORMAT Format)
{
    ZeroMemory(Format, sizeof(*Format));
    Format->Size = sizeof(*Format);
}

#ifdef __cplusplus
extern "C" {
#endif
#ifndef HYDRAHOOK_NO_COREAUDIO
/** Independent, read-only capture of this process and its descendants. */
typedef struct _HYDRAHOOK_PROCESS_AUDIO* HYDRAHOOK_PROCESS_AUDIO;

/** One signed 16-bit stereo frame at 48000 Hz. */
typedef struct _HYDRAHOOK_AUDIO_FRAME
{
    INT16 Left;
    INT16 Right;
} HYDRAHOOK_AUDIO_FRAME;

/** Start asynchronous process loopback on Windows build 20348 or later.
 * No engine or default endpoint change is required. Call outside DllMain.
 * S_OK means the worker started. Poll Read for activation errors.
 */
HYDRAHOOK_API HRESULT HydraHookProcessAudioStart(_Out_ HYDRAHOOK_PROCESS_AUDIO* Capture);

/** Nonblocking single-consumer read. Returns S_FALSE with zero frames while
 * starting or empty, S_OK with data, or the worker failure HRESULT. Dropped
 * counts frames discarded since startup (modulo 2^32). Never use this
 * format to interpret an application's original render buffers.
 */
HYDRAHOOK_API HRESULT HydraHookProcessAudioRead(
    _In_ HYDRAHOOK_PROCESS_AUDIO Capture,
    _Out_writes_to_(Capacity, *Count) HYDRAHOOK_AUDIO_FRAME* Frames,
    _In_ UINT32 Capacity, _Out_ UINT32* Count, _Out_opt_ UINT32* Dropped);

/** Signal cancellation without releasing the handle. May overlap a read.
 * The caller must keep the handle alive until this call and all reads return,
 * then call HydraHookProcessAudioStop once. NULL is accepted.
 */
HYDRAHOOK_API VOID HydraHookProcessAudioRequestStop(_In_opt_ HYDRAHOOK_PROCESS_AUDIO Capture);

/** Release the handle once, after reads end. NULL is accepted. Signals
 * asynchronous stop without waiting for COM or calling back into the owner.
 * The worker retains its module while Windows holds the activation handler.
 * Foreign release threads can delay physical DLL unload until thread exit.
 */
HYDRAHOOK_API VOID HydraHookProcessAudioStop(_In_opt_ HYDRAHOOK_PROCESS_AUDIO Capture);

/** Return TRUE and the original HRESULT only inside the corresponding ARC post callback.
 * Check the result before reading GetBuffer output; failure leaves no usable data.
 */
HYDRAHOOK_API BOOL HydraHookEngineGetARCCallResult(
    _In_ PHYDRAHOOK_EVT_POST_EXTENSION Extension, _Out_ HRESULT* Result);

/** Query a live render client, or pass NULL for the default endpoint mix.
 * Returns FALSE if unavailable or busy. On TRUE, require IsExact before accessing
 * samples: the endpoint mix need not match a stream created before hooking.
 * Before using a borrowed pointer, match both StreamId and nonzero PacketId
 * across the two callbacks. Callback delivery can skip individual calls.
 */
HYDRAHOOK_API BOOL HydraHookEngineGetARCFormat(
    _In_opt_ IAudioRenderClient* Client, _Inout_ PHYDRAHOOK_ARC_FORMAT Format);

/** Like HydraHookEngineGetARCFormat, with opt-in layout recovery for streams
 * already running at hook time. Tracked initialization records take priority.
 * Recovery is limited to a supported AudioSes implementation and the current
 * packet's post-GetBuffer or pre-ReleaseBuffer callback. If Recovered is TRUE,
 * the exact layout describes the live samples, ShareMode is shared, and the
 * original StreamFlags are unavailable (reported as zero). The descriptor may
 * have been normalized to WAVEFORMATEXTENSIBLE. Require IsExact and matching
 * nonzero StreamId and PacketId at both callbacks before using sample data.
 * Built-in matches take priority. On x64 a signed local AudioSes catalog can
 * enable recovery asynchronously. While verification is pending or no build
 * matches, the display-only fallback still applies to untracked streams.
 */
HYDRAHOOK_API BOOL HydraHookEngineGetARCFormatWithRecovery(
    _In_opt_ IAudioRenderClient* Client, _Inout_ PHYDRAHOOK_ARC_FORMAT Format, _Out_ BOOL* Recovered);
#endif
#ifdef __cplusplus
}
#endif

/** @brief Pre-GetBuffer callback for IAudioRenderClient. */
typedef
_Function_class_(EVT_HYDRAHOOK_ARC_PRE_GET_BUFFER)
VOID
EVT_HYDRAHOOK_ARC_PRE_GET_BUFFER(
    IAudioRenderClient*             client,
    UINT32                          NumFramesRequested,
    BYTE                            **ppData,
    PHYDRAHOOK_EVT_PRE_EXTENSION     Extension
);

typedef EVT_HYDRAHOOK_ARC_PRE_GET_BUFFER *PFN_HYDRAHOOK_ARC_PRE_GET_BUFFER;

/** @brief Post-GetBuffer callback for IAudioRenderClient. */
typedef
_Function_class_(EVT_HYDRAHOOK_ARC_POST_GET_BUFFER)
VOID
EVT_HYDRAHOOK_ARC_POST_GET_BUFFER(
    IAudioRenderClient*             client,
    UINT32                          NumFramesRequested,
    BYTE                            **ppData,
    PHYDRAHOOK_EVT_POST_EXTENSION    Extension
);

typedef EVT_HYDRAHOOK_ARC_POST_GET_BUFFER *PFN_HYDRAHOOK_ARC_POST_GET_BUFFER;

/** @brief Pre-ReleaseBuffer callback for IAudioRenderClient. */
typedef
_Function_class_(EVT_HYDRAHOOK_ARC_PRE_RELEASE_BUFFER)
VOID
EVT_HYDRAHOOK_ARC_PRE_RELEASE_BUFFER(
    IAudioRenderClient*             client,
    UINT32                          NumFramesWritten,
    DWORD                           dwFlags,
    PHYDRAHOOK_EVT_PRE_EXTENSION     Extension
);

typedef EVT_HYDRAHOOK_ARC_PRE_RELEASE_BUFFER *PFN_HYDRAHOOK_ARC_PRE_RELEASE_BUFFER;

/** @brief Post-ReleaseBuffer callback for IAudioRenderClient. */
typedef
_Function_class_(EVT_HYDRAHOOK_ARC_POST_RELEASE_BUFFER)
VOID
EVT_HYDRAHOOK_ARC_POST_RELEASE_BUFFER(
    IAudioRenderClient*             client,
    UINT32                          NumFramesWritten,
    DWORD                           dwFlags,
    PHYDRAHOOK_EVT_POST_EXTENSION    Extension
);

typedef EVT_HYDRAHOOK_ARC_POST_RELEASE_BUFFER *PFN_HYDRAHOOK_ARC_POST_RELEASE_BUFFER;

/**
 * @brief Core Audio (IAudioRenderClient) event callback collection.
 */
typedef struct _HYDRAHOOK_ARC_EVENT_CALLBACKS
{
    PFN_HYDRAHOOK_ARC_PRE_GET_BUFFER         EvtHydraHookARCPreGetBuffer;
    PFN_HYDRAHOOK_ARC_POST_GET_BUFFER        EvtHydraHookARCPostGetBuffer;
    
    PFN_HYDRAHOOK_ARC_PRE_RELEASE_BUFFER     EvtHydraHookARCPreReleaseBuffer;
    PFN_HYDRAHOOK_ARC_POST_RELEASE_BUFFER    EvtHydraHookARCPostReleaseBuffer;

} HYDRAHOOK_ARC_EVENT_CALLBACKS, *PHYDRAHOOK_ARC_EVENT_CALLBACKS;

/**
 * @brief Initializes Core Audio callback collection (zeros all pointers).
 * @param[out] Callbacks Callback structure to initialize.
 */
VOID FORCEINLINE HYDRAHOOK_ARC_EVENT_CALLBACKS_INIT(
    _Out_ PHYDRAHOOK_ARC_EVENT_CALLBACKS Callbacks
)
{
    ZeroMemory(Callbacks, sizeof(HYDRAHOOK_ARC_EVENT_CALLBACKS));
}

#endif // HydraHookCoreAudio_h__
