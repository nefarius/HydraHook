#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include "../../src/HydraHook/EngineIpc.h"

#include <cstdio>
#include <cstring>

struct HydraHookTestState
{
    volatile LONG hooked;
    volatile LONG version;
    volatile LONG presentPre;
    volatile LONG presentPost;
    volatile LONG resizePre;
    volatile LONG resizePost;
    volatile LONG preUnhook;
    volatile LONG postUnhook;
};

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* message)
    {
        if (condition)
            return;

        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }

    LRESULT CALLBACK SmokeWndProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
    {
        return DefWindowProcW(window, message, wparam, lparam);
    }

    HMODULE LoadHost()
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH)
            return nullptr;

        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash == nullptr)
            return nullptr;

        if (wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>(slash + 1 - path), L"HydraHookTestHost.dll") != 0)
            return nullptr;

        return LoadLibraryW(path);
    }

    DWORD WINAPI UnloadHost(LPVOID parameter)
    {
        const BOOL result = FreeLibrary(static_cast<HMODULE>(parameter));
        return result ? TRUE : GetLastError();
    }

    DWORD TryUnloadHost(HMODULE host)
    {
        const HANDLE thread = CreateThread(nullptr, 0, UnloadHost, host, 0, nullptr);
        Check(thread != nullptr, "unload thread");
        if (!thread)
            return 0;
        const DWORD waited = WaitForSingleObject(thread, 20000);
        if (waited != WAIT_OBJECT_0)
        {
            std::fprintf(stderr, "FAIL: FreeLibrary wait (0x%08lX)\n", static_cast<unsigned long>(waited));
            TerminateProcess(GetCurrentProcess(), 1);
        }
        DWORD result = 0;
        Check(GetExitCodeThread(thread, &result) != 0, "get unload thread exit code");
        CloseHandle(thread);
        return result;
    }

    volatile LONG quitEjectResult = -1;

    void AttemptConcurrentEject()
    {
        const auto host = GetModuleHandleW(L"HydraHookTestHost.dll");
        InterlockedExchange(&quitEjectResult, static_cast<LONG>(TryUnloadHost(host)));
    }

    DWORD WINAPI QuitSplashThread(LPVOID)
    {
        MSG msg{};
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
        PostQuitMessage(42);
        return PeekMessageW(&msg, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)
            && msg.message == WM_QUIT && msg.wParam == 42;
    }

    bool StopOnThreadQuit(HMODULE host, bool requestRehook)
    {
        using SetObserver = void (*)(void (*)());
        const auto observe = reinterpret_cast<SetObserver>(GetProcAddress(host, "HydraHookTest_SetQuitObserver"));
        if (!observe)
            return false;
        InterlockedExchange(&quitEjectResult, -1);
        observe(AttemptConcurrentEject);
        const HANDLE splash = CreateThread(nullptr, 0, QuitSplashThread, nullptr, 0, nullptr);
        if (!splash)
            return false;
        DWORD result = 0;
        const bool forwarded = WaitForSingleObject(splash, 15000) == WAIT_OBJECT_0
            && GetExitCodeThread(splash, &result) && result == TRUE;
        CloseHandle(splash);
        if (!forwarded || GetModuleHandleW(L"HydraHookTestHost.dll") != host)
            return false;

        observe(nullptr);
        if (quitEjectResult != ERROR_BUSY)
        {
            Check(false, "eject during quit is busy and leaves recovery enabled");
            return false;
        }

        wchar_t stateName[96]{}, eventName[96]{};
        HydraHookIpcFormatNames(GetCurrentProcessId(), reinterpret_cast<std::uintptr_t>(host),
                                stateName, 96, eventName, 96);
        const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, stateName);
        if (!mapping)
            return false;
        const auto* status = static_cast<const HydraHookIpcStatus*>(
            MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(HydraHookIpcStatus)));
        bool stopped = false;
        if (status)
        {
            const auto deadline = GetTickCount64() + 5000;
            const volatile auto* shared = status;
            do
            {
                const auto before = shared->State;
                MemoryBarrier();
                HydraHookIpcStatus snapshot{};
                std::memcpy(&snapshot, status, sizeof(snapshot));
                MemoryBarrier();
                const auto after = shared->State;
                if (before == HydraHookIpcStateStopped && before == snapshot.State && before == after
                    && snapshot.Magic == HydraHookIpcMagic && snapshot.Version == HydraHookIpcVersion
                    && snapshot.Size == sizeof(snapshot))
                {
                    stopped = snapshot.ShutdownOrigin == HydraHookIpcShutdownOriginPostQuitMessage
                        && (snapshot.Flags & HydraHookIpcFlagRehookSupported) != 0;
                    break;
                }
                Sleep(10);
            } while (GetTickCount64() < deadline);
            UnmapViewOfFile(status);
        }
        CloseHandle(mapping);
        if (!stopped || !requestRehook)
            return stopped;

        const HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
        if (!event)
            return false;
        const bool signaled = SetEvent(event) != FALSE;
        CloseHandle(event);
        return signaled;
    }

    bool WaitForPresent(IDXGISwapChain* chain, const HydraHookTestState* state, LONG previous)
    {
        const ULONGLONG deadline = GetTickCount64() + 20000;
        while (GetTickCount64() < deadline)
        {
            if (SUCCEEDED(chain->Present(0, 0)) && state->presentPost > previous)
                return true;
            Sleep(50);
        }
        return false;
    }
}

int main()
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW windowClass = {};
    windowClass.lpfnWndProc = SmokeWndProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = L"HydraHookWarpSmoke";
    if (RegisterClassW(&windowClass) == 0)
    {
        std::fprintf(stderr, "FAIL: RegisterClassW (%lu)\n", GetLastError());
        return 1;
    }

    HWND window = CreateWindowExW(
        0,
        windowClass.lpszClassName,
        L"HydraHookWarpSmoke",
        WS_OVERLAPPEDWINDOW,
        0,
        0,
        64,
        64,
        nullptr,
        nullptr,
        instance,
        nullptr);
    Check(window != nullptr, "hidden window");
    if (window == nullptr)
        return 1;

    // Load d3d12.dll alongside d3d11.dll before the host initializes so the
    // engine probes both APIs against the shared DXGI swap chain vtable.
    const HMODULE d3d12Module = LoadLibraryW(L"d3d12.dll");

    const HMODULE host = LoadHost();
    Check(host != nullptr, "HydraHookTestHost.dll loaded");
    if (host == nullptr)
    {
        std::fprintf(stderr, "LoadLibrary error %lu\n", GetLastError());
        DestroyWindow(window);
        return 1;
    }

    using GetStateFn = HydraHookTestState* (*)();
    auto* getState = reinterpret_cast<GetStateFn>(GetProcAddress(host, "HydraHookTest_GetState"));
    Check(getState != nullptr, "HydraHookTest_GetState exported");
    HydraHookTestState* state = getState != nullptr ? getState() : nullptr;
    Check(state != nullptr, "test state");
    if (state == nullptr)
    {
        FreeLibrary(host);
        DestroyWindow(window);
        return 1;
    }

    DXGI_SWAP_CHAIN_DESC description = {};
    description.BufferCount = 1;
    description.BufferDesc.Width = 64;
    description.BufferDesc.Height = 64;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.OutputWindow = window;
    description.SampleDesc.Count = 1;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapChain = nullptr;
    const HRESULT created = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_WARP,
        nullptr,
        0,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        &description,
        &swapChain,
        &device,
        nullptr,
        &context);
    Check(SUCCEEDED(created), "WARP device and swap chain");
    if (FAILED(created))
        std::fprintf(stderr, "D3D11CreateDeviceAndSwapChain HRESULT 0x%08lX\n", static_cast<unsigned long>(created));

    const ULONGLONG deadline = GetTickCount64() + 20000;
    HRESULT presentResult = E_FAIL;
    if (swapChain != nullptr)
    {
        while (GetTickCount64() < deadline && state->hooked == 0)
        {
            presentResult = swapChain->Present(0, 0);
            Sleep(50);
        }
    }

    Check(state->hooked == 1, "game hooked callback");
    Check(state->version == HydraHookDirect3DVersion11, "hooked version is D3D11");
    using GameVersionFn = HYDRAHOOK_D3D_VERSION (*)();
    auto* gameVersion = reinterpret_cast<GameVersionFn>(GetProcAddress(host, "HydraHookTest_GameVersion"));
    Check(gameVersion != nullptr && gameVersion() == HydraHookDirect3DVersion11, "engine GameVersion is D3D11");
    if (swapChain != nullptr)
    {
        IDXGISwapChain1* swapChain1 = nullptr;
        if (SUCCEEDED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain1))) && swapChain1 != nullptr)
        {
            DXGI_PRESENT_PARAMETERS presentParameters{};
            const LONG hookedBeforePresent1 = state->hooked;
            const LONG presentPreBeforePresent1 = state->presentPre;
            const LONG presentPostBeforePresent1 = state->presentPost;
            const HRESULT present1 = swapChain1->Present1(0, 0, &presentParameters);
            Check(SUCCEEDED(present1), "Present1");
            Check(state->hooked == hookedBeforePresent1, "Present1 does not announce a second hook");
            Check(state->presentPre > presentPreBeforePresent1, "Present1 increments pre-Present");
            Check(state->presentPost > presentPostBeforePresent1, "Present1 increments post-Present");
            swapChain1->Release();
        }
    }
    Check(state->presentPre > 0, "pre-Present fired");
    Check(state->presentPost > 0, "post-Present fired");

    if (swapChain != nullptr)
    {
        while (GetTickCount64() < deadline && (state->resizePre == 0 || state->resizePost == 0))
        {
            const HRESULT resized = swapChain->ResizeBuffers(0, 64, 64, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(resized))
            {
                std::fprintf(stderr, "ResizeBuffers HRESULT 0x%08lX\n", static_cast<unsigned long>(resized));
                Check(false, "ResizeBuffers");
                break;
            }
            if (state->resizePre == 0 || state->resizePost == 0)
                Sleep(50);
        }
    }
    Check(state->resizePre > 0, "pre-ResizeBuffers fired");
    Check(state->resizePost > 0, "post-ResizeBuffers fired");

    // Full hook, unhook, rehook cycle in the same loaded DLL
    using LifecycleFn = HYDRAHOOK_ERROR (*)();
    auto* unhook = reinterpret_cast<LifecycleFn>(GetProcAddress(host, "HydraHookTest_Unhook"));
    auto* rehook = reinterpret_cast<LifecycleFn>(GetProcAddress(host, "HydraHookTest_Rehook"));
    Check(unhook != nullptr && rehook != nullptr, "unhook/rehook exported");
    if (swapChain != nullptr && unhook != nullptr && rehook != nullptr)
    {
        Check(unhook() == HYDRAHOOK_ERROR_NONE, "unhook succeeds");
        Check(state->preUnhook == 1, "pre-unhook fired once");
        Check(state->postUnhook == 1, "post-unhook fired once");
        Check(GetModuleHandleW(L"HydraHookTestHost.dll") == host, "host stays loaded after unhook");
        Check(unhook() == HYDRAHOOK_ERROR_NONE, "second unhook is a no-op");
        Check(state->preUnhook == 1, "second unhook does not repeat callbacks");

        const LONG presentPreBefore = state->presentPre;
        const LONG presentPostBefore = state->presentPost;
        const LONG resizePreBefore = state->resizePre;
        const LONG resizePostBefore = state->resizePost;
        for (int i = 0; i < 5; ++i)
            Check(SUCCEEDED(swapChain->Present(0, 0)), "Present while unhooked");
        Check(SUCCEEDED(swapChain->ResizeBuffers(0, 64, 64, DXGI_FORMAT_UNKNOWN, 0)), "ResizeBuffers while unhooked");
        Check(state->presentPre == presentPreBefore && state->presentPost == presentPostBefore,
              "no Present callbacks while unhooked");
        Check(state->resizePre == resizePreBefore && state->resizePost == resizePostBefore,
              "no ResizeBuffers callbacks while unhooked");

        Check(rehook() == HYDRAHOOK_ERROR_NONE, "rehook succeeds");
        const ULONGLONG rehookDeadline = GetTickCount64() + 20000;
        while (GetTickCount64() < rehookDeadline && state->hooked < 2)
        {
            swapChain->Present(0, 0);
            Sleep(50);
        }
        Check(state->hooked == 2, "game hooked callback fires again after rehook");
        Check(state->version == HydraHookDirect3DVersion11, "rehooked version is D3D11");
        Check(state->presentPre > presentPreBefore, "pre-Present fires after rehook");
        Check(state->presentPost > presentPostBefore, "post-Present fires after rehook");

        while (GetTickCount64() < rehookDeadline
            && (state->resizePre == resizePreBefore || state->resizePost == resizePostBefore))
        {
            if (FAILED(swapChain->ResizeBuffers(0, 64, 64, DXGI_FORMAT_UNKNOWN, 0)))
            {
                Check(false, "ResizeBuffers after rehook");
                break;
            }
            Sleep(50);
        }
        Check(state->resizePre > resizePreBefore, "pre-ResizeBuffers fires after rehook");
        Check(state->resizePost > resizePostBefore, "post-ResizeBuffers fires after rehook");
    }

    // A splash thread can quit while the game's render loop continues.
    const LONG beforeQuit = state->presentPost;
    if (!swapChain || !StopOnThreadQuit(host, true) || !WaitForPresent(swapChain, state, beforeQuit))
    {
        Check(false, "premature WM_QUIT allows IPC rehook and resumes Present callbacks");
        return 1;
    }

    static volatile LONG detachResult = -1;
    using SetDetachResultFn = void (*)(volatile LONG*);
    const auto setDetachResult = reinterpret_cast<SetDetachResultFn>(
        GetProcAddress(host, "HydraHookTest_SetDetachResult"));
    Check(setDetachResult != nullptr, "detach observer exported");
    if (setDetachResult)
        setDetachResult(&detachResult);
    using SetLifecycleLockFn = void (*)(BOOL);
    const auto setLifecycleLock = reinterpret_cast<SetLifecycleLockFn>(
        GetProcAddress(host, "HydraHookTest_SetLifecycleLock"));
    Check(setLifecycleLock != nullptr, "lifecycle lock test helper exported");
    if (setLifecycleLock)
    {
        setLifecycleLock(TRUE);
        Check(TryUnloadHost(host) == ERROR_BUSY, "FreeLibrary reports lifecycle contention");
        if (GetModuleHandleW(L"HydraHookTestHost.dll") != host)
            return 1;
        setLifecycleLock(FALSE);
    }
    Check(TryUnloadHost(host) == TRUE, "FreeLibrary unload thread exits with TRUE after retry");
    Check(GetModuleHandleW(L"HydraHookTestHost.dll") == nullptr, "host unloaded");
    Check(detachResult == HYDRAHOOK_ERROR_INVALID_HMODULE_HANDLE,
          "FreeLibrary destroys the engine before DLL_PROCESS_DETACH");

    if (GetModuleHandleW(L"HydraHookTestHost.dll") != nullptr)
        return 1;
    const HMODULE reloaded = LoadHost();
    const auto freshState = reloaded ? reinterpret_cast<GetStateFn>(
        GetProcAddress(reloaded, "HydraHookTest_GetState")) : nullptr;
    const auto* fresh = freshState ? freshState() : nullptr;
    if (!fresh || fresh->preUnhook != 0 || !WaitForPresent(swapChain, fresh, 0))
    {
        Check(false, "same-path reload creates a fresh host with working Present callbacks");
        return 1;
    }
    // Ejection must also work before the watcher has signaled the rehook event.
    Check(StopOnThreadQuit(reloaded, false), "second quit leaves a recoverable stopped host");
    Check(TryUnloadHost(reloaded) == TRUE, "eject while stopped");
    Check(GetModuleHandleW(L"HydraHookTestHost.dll") == nullptr, "stopped host unloaded");

    swapChain->Release();
    if (context != nullptr)
        context->Release();
    if (device != nullptr)
        device->Release();
    DestroyWindow(window);

    if (d3d12Module != nullptr)
        FreeLibrary(d3d12Module);

    if (g_failures != 0)
    {
        std::fprintf(stderr, "%d smoke assertion(s) failed (last Present 0x%08lX)\n",
                     g_failures,
                     static_cast<unsigned long>(presentResult));
        return 1;
    }

    std::puts("HydraHookWarpSmokeTests passed");
    return 0;
}
