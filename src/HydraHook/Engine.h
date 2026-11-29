/**
 * @file Engine.h
 * @brief Internal engine structure and callback invocation macros.
 *
 * Defines the opaque HYDRAHOOK_ENGINE layout and macros for invoking
 * version-specific callbacks. Internal use only; not part of public API.
 *
 * @internal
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


#pragma once

#include <atomic>
#include <memory>
#include <mutex>

namespace spdlog
{
	class logger;
}

#include "EngineIpc.h"

/**
 * @brief Once-per-hook announcement guard that can be re-armed.
 *
 * Replaces function-local std::once_flag so a hook, unhook, rehook cycle announces
 * each hook again. Zero-cost fast path is one acquire load.
 */
class ResettableOnce
{
public:
    /** @brief Runs fn once until reset() is called; concurrent callers wait for the first. */
    template <typename Fn>
    void call(Fn&& fn)
    {
        if (done_.load(std::memory_order_acquire))
            return;

        std::lock_guard<std::mutex> lock(mutex_);
        if (done_.load(std::memory_order_acquire))
            return;

        fn();
        done_.store(true, std::memory_order_release);
    }

    /** @brief Re-arms the guard. */
    void reset()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_.store(false, std::memory_order_release);
    }

private:
    std::mutex mutex_;
    std::atomic<bool> done_{false};
};

/**
 * @brief Internal engine instance structure (opaque in public API).
 */
typedef struct _HYDRAHOOK_ENGINE
{
    HMODULE HostInstance = nullptr;          /**< Host DLL module handle. */
    HMODULE DllModule = nullptr;
    std::atomic<HYDRAHOOK_D3D_VERSION> GameVersion{HydraHookDirect3DVersionUnknown}; /**< Detected render API version. */
    HYDRAHOOK_ENGINE_CONFIG EngineConfig{}; /**< Configuration at creation. */
    HYDRAHOOK_D3D9_EVENT_CALLBACKS EventsD3D9{};   /**< D3D9 callbacks. */
    HYDRAHOOK_D3D10_EVENT_CALLBACKS EventsD3D10{}; /**< D3D10 callbacks. */
    HYDRAHOOK_D3D11_EVENT_CALLBACKS EventsD3D11{}; /**< D3D11 callbacks. */
    HYDRAHOOK_D3D12_EVENT_CALLBACKS EventsD3D12{}; /**< D3D12 callbacks. */
    HYDRAHOOK_ARC_EVENT_CALLBACKS EventsARC{};    /**< Core Audio callbacks. */
    HYDRAHOOK_D3D9_EVENT_CALLBACKS SavedEventsD3D9{};   /**< Registered tables restored by rehook. */
    HYDRAHOOK_D3D10_EVENT_CALLBACKS SavedEventsD3D10{};
    HYDRAHOOK_D3D11_EVENT_CALLBACKS SavedEventsD3D11{};
    HYDRAHOOK_D3D12_EVENT_CALLBACKS SavedEventsD3D12{};
    HYDRAHOOK_ARC_EVENT_CALLBACKS SavedEventsARC{};
    SRWLOCK LifecycleLock = SRWLOCK_INIT;    /**< Serializes unhook and rehook. */
    std::atomic<bool> SkipDllUnloadOnExit{false};   /**< Worker exits with ExitThread instead of FreeLibraryAndExitThread. */
    std::atomic<bool> DrainIncomplete{false};       /**< Worker timed out draining in-flight callbacks; unhook is not complete until they return. */
    HANDLE EngineThread = nullptr;           /**< Hook worker thread. */
    HANDLE EngineCancellationEvent = nullptr; /**< Shutdown signal. */
    std::atomic<PVOID> CustomContext{nullptr}; /**< User-allocated context; published with release, read with acquire. */
    BOOL CrashHandlerInstalled = FALSE;      /**< TRUE if this instance enabled the crash handler. */
    std::atomic<bool> ShutdownCleanupDone{false};   /**< Set when PerformShutdownCleanup has run; skip on re-entry (e.g. DllMainProcessDetach after FreeLibraryHook). */
    std::atomic<bool> FreeLibraryHookActive{false}; /**< TRUE when shutdown was initiated by the FreeLibrary hook; engine thread must not call FreeLibraryAndExitThread. */
    HANDLE IpcStateMap = nullptr;            /**< Pagefile-backed status section. */
    PVOID IpcStateView = nullptr;            /**< Writable view of @c HydraHookIpcStatus. */
    HANDLE RehookEvent = nullptr;            /**< Auto-reset event signaled by an external rehook request. */
    PTP_WAIT RehookWait = nullptr;           /**< Thread-pool wait armed only while stopped and recoverable. */
    std::atomic<int32_t> RehookWaitPhase{HydraHookIpcPhaseIdle}; /**< Idle, armed, in the callback, or in the callback with another caller's wait. */
    std::atomic<uint32_t> RehookOwnerThread{0}; /**< Thread id of the callback that owns @c RehookWaitPhase. 0 when none. */
    std::atomic<bool> RehookDisabled{false}; /**< Destroy won the race; the callback must not restart the worker. */
    std::atomic<uint32_t> IpcGeneration{0};  /**< Copied into the status block. Starts at 1. */
    std::atomic<uint32_t> LastShutdownOrigin{HydraHookIpcShutdownOriginNone}; /**< Last @c PerformShutdownCleanup origin. */

    struct RenderPipelineState
    {
        std::atomic<IDXGISwapChain*> pSwapChain{nullptr};      /**< D3D10/11/12 swap chain. */
        std::atomic<LPDIRECT3DDEVICE9> pD3D9Device{nullptr};   /**< D3D9 device. */
        std::atomic<LPDIRECT3DDEVICE9EX> pD3D9ExDevice{nullptr}; /**< D3D9Ex device. */
    } RenderPipeline{};

    struct
    {
        IAudioRenderClient *pARC = nullptr; /**< Core Audio render client. */
    } CoreAudio{};

} HYDRAHOOK_ENGINE;

/**
 * @brief Publishes a RenderPipeline pointer. Render threads write it while other threads look
 *        engines up by it (HydraHookEngineGetHandleFrom*), so every access goes through these.
 */
template <typename T, typename U>
inline void StoreRenderPipelinePtr(std::atomic<T*>& slot, U* value)
{
    if (slot.load(std::memory_order_relaxed) == value)
        return;
    slot.store(value, std::memory_order_release);
}

/** @brief Resets every RenderPipeline pointer atomically, so concurrent lookups never see a torn value. */
template <typename Pipeline>
inline void ClearRenderPipeline(Pipeline& pipeline)
{
    pipeline.pSwapChain.store(nullptr, std::memory_order_release);
    pipeline.pD3D9Device.store(nullptr, std::memory_order_release);
    pipeline.pD3D9ExDevice.store(nullptr, std::memory_order_release);
}

template <typename T>
inline T* LoadRenderPipelinePtr(const std::atomic<T*>& slot)
{
    return slot.load(std::memory_order_acquire);
}

/**
 * @brief Lock-free tracker for in-flight hook lambda invocations.
 *
 * Allows the engine thread to wait for all render-thread callbacks to
 * complete before unloading the DLL.  The hot path is two atomic
 * increments/decrements (lock xadd on x86-64) and one flag load -- no
 * mutex, no kernel transition.
 */
struct HookActivityTracker
{
    alignas(64) static inline std::atomic<int32_t> s_active{0};
    alignas(64) static inline std::atomic<bool> s_shutting_down{false};

    /**
     * @brief RAII guard placed at the top of every hook lambda.
     *
     * Increments the in-flight count on construction, decrements on
     * destruction.  The @c invoke flag is captured once so that pre-
     * and post-callbacks are always symmetric (both run or neither).
     */
    struct Guard
    {
        bool invoke;

        Guard() noexcept
        {
            s_active.fetch_add(1, std::memory_order_seq_cst);
            invoke = !s_shutting_down.load(std::memory_order_seq_cst);
        }

        ~Guard() noexcept
        {
            s_active.fetch_sub(1, std::memory_order_release);
        }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };

    /** @brief Sets the shutdown flag so new Guard instances skip callbacks. */
    static void shutdown() noexcept
    {
        s_shutting_down.store(true, std::memory_order_seq_cst);
    }

    /** @brief Clears the shutdown flag so a rehook invokes callbacks again. */
    static void reset() noexcept
    {
        s_shutting_down.store(false, std::memory_order_seq_cst);
    }

    /**
     * @brief Spin-waits until every in-flight lambda has returned.
     *
     * Only called once at shutdown, after all hooks have been removed
     * (so no new entries are possible).  Yields the time-slice on each
     * iteration to avoid burning a core.
     *
     * @param timeout_ms Maximum time to wait.
     * @return true if drained, false on timeout.
     */
    static bool drain(DWORD timeout_ms = 5000) noexcept
    {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        while (s_active.load(std::memory_order_seq_cst) > 0)
        {
            if (GetTickCount64() >= deadline)
                return false;
            SwitchToThread();
        }
        return true;
    }
};

/** @brief Pins the module that contains this engine for the rest of the process. */
bool HydraHookPinWorkerModule();

/** @brief Swaps the process logger to a HydraHook-owned async pool. Call from the worker, not DllMain. */
void HydraHookLoggingEnableAsync();

/** @brief Flushes, restores the sync logger, and joins the async pool. Call from the worker, not DllMain. */
void HydraHookLoggingDisableAsync();

/** @brief Clones the registered HYDRAHOOK logger; replacement cannot drop it during this call.
 *  DllMain paths pass allowAsync=false: skip async loggers and try-lock so detach cannot
 *  wait on the host logger lock under the loader lock. */
std::shared_ptr<spdlog::logger> HydraHookCloneRegisteredLogger(const char* channel, bool allowAsync = true);

/** @brief Tears down the registered engine before explicit unload. Busy failures keep the hook installed. */
HYDRAHOOK_ERROR HydraHookEngineDestroyBeforeUnload(HMODULE host, bool (*detachFreeLibraryHook)() noexcept);

/** @brief Invokes EvtHydraHookGameHooked if non-NULL. */
#define INVOKE_HYDRAHOOK_GAME_HOOKED(_engine_, _version_)    \
    do {                                                     \
        (_engine_)->GameVersion = (_version_);              \
        HydraHookIpcPublish((_engine_), HydraHookIpcStateHooked, HydraHookIpcShutdownOriginNone, \
                            static_cast<std::uint32_t>(_version_), 0); \
        if ((_engine_)->EngineConfig.EvtHydraHookGameHooked) \
            (_engine_)->EngineConfig.EvtHydraHookGameHooked((_engine_), (_version_)); \
    } while (0)

/** @brief Invokes D3D9 callback if registered. */
#define INVOKE_D3D9_CALLBACK(_engine_, _callback_, ...)              \
    do {                                                             \
        const auto _pfn_ = (_engine_)->EventsD3D9._callback_;       \
        if (_pfn_) _pfn_(##__VA_ARGS__);                             \
    } while(0)

/** @brief Invokes D3D10 callback if registered. */
#define INVOKE_D3D10_CALLBACK(_engine_, _callback_, ...)             \
    do {                                                             \
        const auto _pfn_ = (_engine_)->EventsD3D10._callback_;      \
        if (_pfn_) _pfn_(##__VA_ARGS__);                             \
    } while(0)

/** @brief Invokes D3D11 callback if registered. */
#define INVOKE_D3D11_CALLBACK(_engine_, _callback_, ...)             \
    do {                                                             \
        const auto _pfn_ = (_engine_)->EventsD3D11._callback_;      \
        if (_pfn_) _pfn_(##__VA_ARGS__);                             \
    } while(0)

/** @brief Invokes D3D12 callback if registered. */
#define INVOKE_D3D12_CALLBACK(_engine_, _callback_, ...)             \
    do {                                                             \
        const auto _pfn_ = (_engine_)->EventsD3D12._callback_;      \
        if (_pfn_) _pfn_(##__VA_ARGS__);                             \
    } while(0)

/** @brief Invokes Core Audio callback if registered. */
#define INVOKE_ARC_CALLBACK(_engine_, _callback_, ...)               \
    do {                                                             \
        const auto _pfn_ = (_engine_)->EventsARC._callback_;        \
        if (_pfn_) _pfn_(##__VA_ARGS__);                             \
    } while(0)
