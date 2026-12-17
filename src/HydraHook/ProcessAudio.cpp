// SPDX-License-Identifier: MIT
#ifndef HYDRAHOOK_NO_COREAUDIO
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <wrl.h>
#include <array>
#include <atomic>
#include <algorithm>
#include <memory>
#include <new>
#include "HydraHook/Engine/HydraHookCoreAudio.h"

#pragma comment(lib, "Mmdevapi.lib")
extern thread_local bool g_releasingWorkerReference;

using Microsoft::WRL::ComPtr;

struct _HYDRAHOOK_PROCESS_AUDIO
{
    // One owner and one worker. Neither calls into the other on shutdown.
    std::atomic<unsigned> references{2};
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HMODULE module{};
    std::atomic<HRESULT> status{S_FALSE};
    std::array<HYDRAHOOK_AUDIO_FRAME, 16384> ring{};
    std::atomic<UINT32> written{}, consumed{}, dropped{};

    ~_HYDRAHOOK_PROCESS_AUDIO()
    {
        if (stop)
            CloseHandle(stop);
    }

    void Release()
    {
        if (--references == 0)
            delete this;
    }

    void Push(const BYTE* data, UINT32 count, DWORD flags)
    {
        const auto start = written.load(std::memory_order_relaxed);
        const auto available = static_cast<UINT32>(ring.size()) - (start - consumed.load(std::memory_order_acquire));
        const auto accepted = std::min(count, available);
        for (UINT32 i = 0; i < accepted; ++i)
        {
            auto& frame = ring[(start + i) % ring.size()];
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data)
                frame = {};
            else
                memcpy(&frame, data + i * sizeof(frame), sizeof(frame));
        }
        written.store(start + accepted, std::memory_order_release);
        dropped.fetch_add(count - accepted, std::memory_order_relaxed);
    }
};

namespace
{
    // A foreign Release can still be returning through DLL code after its
    // decrement. Share one loader reference per releasing thread across all
    // captures. A threadpool wait requires no parked capture worker.
    struct ReleaseWait
    {
        HMODULE module;
        HANDLE thread;
    };

    void CALLBACK ReleaseModule(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WAIT wait, TP_WAIT_RESULT)
    {
        std::unique_ptr<ReleaseWait> release(static_cast<ReleaseWait*>(context));
        FreeLibraryWhenCallbackReturns(instance, release->module);
        CloseHandle(release->thread);
        CloseThreadpoolWait(wait);
    }

    bool ProtectReleaseThread() noexcept
    {
        static thread_local bool protectedThread = false;
        if (protectedThread)
            return true;
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&ReleaseModule), &module))
            return false;

        // If a wait cannot be armed, conservatively retain this reference.
        protectedThread = true;
        HANDLE thread{};
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
            &thread, SYNCHRONIZE, FALSE, 0))
            return true;
        auto* context = new (std::nothrow) ReleaseWait{module, thread};
        const auto wait = context ? CreateThreadpoolWait(ReleaseModule, context, nullptr) : nullptr;
        if (wait)
            SetThreadpoolWait(wait, thread, nullptr);
        else
        {
            delete context;
            CloseHandle(thread);
        }
        return true;
    }

    using ActivationBase = Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase>;

    class Activation final : public ActivationBase
    {
    public:
        const DWORD worker = GetCurrentThreadId();
        std::atomic<bool> retainWorkerReference{};

        ULONG STDMETHODCALLTYPE Release() override
        {
            if (GetCurrentThreadId() != worker && !ProtectReleaseThread())
                retainWorkerReference.store(true);
            return ActivationBase::Release();
        }

        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Activation() { if (ready) CloseHandle(ready); }

        HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override
        {
            SetEvent(ready);
            return S_OK;
        }
    };

    HRESULT Capture(HYDRAHOOK_PROCESS_AUDIO state, bool& retainModule)
    {
        if (WaitForSingleObject(state->stop, 0) == WAIT_OBJECT_0)
            return S_OK;
        auto completion = Microsoft::WRL::Make<Activation>();
        if (!completion || !completion->ready)
            return E_OUTOFMEMORY;
        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT activation{};
        activation.vt = VT_BLOB;
        activation.blob = {sizeof(params), reinterpret_cast<BYTE*>(&params)};
        ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
        HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient), &activation, completion.Get(), &operation);
        ComPtr<IUnknown> result;
        HRESULT activated{};
        if (SUCCEEDED(hr))
        {
            if (WaitForSingleObject(completion->ready, INFINITE) == WAIT_OBJECT_0)
                hr = operation->GetActivateResult(&activated, &result);
            else
                hr = HRESULT_FROM_WIN32(GetLastError());
        }
        operation.Reset();
        // Keep the worker's strong reference until the concrete WRL handler
        // has no external references. Do this even on failure or early Stop.
        // Never wait on a render thread or in the caller of Stop.
        for (;;)
        {
            completion.Get()->AddRef();
            if (completion.Get()->Release() == 1)
                break;
            Sleep(1);
        }
        retainModule = completion->retainWorkerReference.load();
        completion.Reset();
        if (WaitForSingleObject(state->stop, 0) == WAIT_OBJECT_0)
            return S_OK;
        if (FAILED(hr) || FAILED(activated))
            return FAILED(hr) ? hr : activated;
        if (!result)
            return E_UNEXPECTED;
        ComPtr<IAudioClient> client;
        if (FAILED(hr = result.As(&client)))
            return hr;
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
        if (FAILED(hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &format, nullptr)))
            return hr;
        ComPtr<IAudioCaptureClient> input;
        if (FAILED(hr = client->GetService(IID_PPV_ARGS(&input))))
            return hr;
        std::unique_ptr<void, decltype(&CloseHandle)> samples(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
        if (!samples)
            return HRESULT_FROM_WIN32(GetLastError());
        if (FAILED(hr = client->SetEventHandle(samples.get())) || FAILED(hr = client->Start()))
            return hr;
        HANDLE events[]{state->stop, samples.get()};
        for (;;)
        {
            const auto wait = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0 + 1)
            {
                hr = wait == WAIT_OBJECT_0 ? S_OK : HRESULT_FROM_WIN32(GetLastError());
                break;
            }
            do
            {
                BYTE* data{};
                UINT32 frames{};
                DWORD packetFlags{};
                hr = input->GetBuffer(&data, &frames, &packetFlags, nullptr, nullptr);
                if (hr != S_OK)
                    break;
                state->Push(data, frames, packetFlags);
                hr = input->ReleaseBuffer(frames);
            } while (SUCCEEDED(hr) && WaitForSingleObject(state->stop, 0) == WAIT_TIMEOUT);
            if (FAILED(hr))
                break;
        }
        client->Stop();
        return hr;
    }

    DWORD WINAPI Worker(void* context)
    {
        auto state = static_cast<HYDRAHOOK_PROCESS_AUDIO>(context);
        const auto module = state->module;
        bool retainModule = false;
        const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr))
        {
            state->status.store(Capture(state, retainModule));
            CoUninitialize();
        }
        else
            state->status.store(hr);
        state->Release();
        if (retainModule)
            return 0; // Could not prove quiescence. Retain the module for safety.
        g_releasingWorkerReference = true;
        FreeLibraryAndExitThread(module, 0);
    }
}

HRESULT HydraHookProcessAudioStart(HYDRAHOOK_PROCESS_AUDIO* capture)
{
    if (!capture)
        return E_POINTER;
    *capture = nullptr;
    auto state = std::unique_ptr<_HYDRAHOOK_PROCESS_AUDIO>(new (std::nothrow) _HYDRAHOOK_PROCESS_AUDIO);
    if (!state || !state->stop)
        return E_OUTOFMEMORY;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&Worker), &state->module))
        return HRESULT_FROM_WIN32(GetLastError());
    const auto thread = CreateThread(nullptr, 0, Worker, state.get(), 0, nullptr);
    if (!thread)
    {
        const auto hr = HRESULT_FROM_WIN32(GetLastError());
        g_releasingWorkerReference = true;
        FreeLibrary(state->module);
        g_releasingWorkerReference = false;
        return hr;
    }
    CloseHandle(thread);
    *capture = state.release();
    return S_OK;
}

HRESULT HydraHookProcessAudioRead(HYDRAHOOK_PROCESS_AUDIO state, HYDRAHOOK_AUDIO_FRAME* frames,
    UINT32 capacity, UINT32* count, UINT32* dropped)
{
    if (dropped)
        *dropped = 0;
    if (!count)
        return E_POINTER;
    *count = 0;
    if (!state || !frames || !capacity)
        return E_INVALIDARG;
    if (dropped)
        *dropped = state->dropped.load();
    const auto start = state->consumed.load(std::memory_order_relaxed);
    *count = std::min(capacity, state->written.load(std::memory_order_acquire) - start);
    if (!*count)
    {
        const auto hr = state->status.load();
        return FAILED(hr) ? hr : S_FALSE;
    }
    for (UINT32 i = 0; i < *count; ++i)
        frames[i] = state->ring[(start + i) % state->ring.size()];
    state->consumed.store(start + *count, std::memory_order_release);
    return S_OK;
}

void HydraHookProcessAudioRequestStop(HYDRAHOOK_PROCESS_AUDIO state)
{
    if (state)
        SetEvent(state->stop);
}

void HydraHookProcessAudioStop(HYDRAHOOK_PROCESS_AUDIO state)
{
    if (state)
    {
        HydraHookProcessAudioRequestStop(state);
        state->Release();
    }
}
#endif
