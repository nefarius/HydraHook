#include <Windows.h>
#include <dxgi1_4.h>

#include "HydraHook/Engine/HydraHookCore.h"
#include "HydraHook/Engine/HydraHookCoreAudio.h"
#include "HydraHook/Engine/HydraHookDirect3D9.h"
#include "HydraHook/Engine/HydraHookDirect3D10.h"
#include "HydraHook/Engine/HydraHookDirect3D11.h"
#include "HydraHook/Engine/HydraHookDirect3D12.h"

#include "CrashHandler.h"
#include "Engine.h"
#include "EngineIpc.h"
#include "Exceptions.hpp"
#include "Game/Game.h"
#include "Game/DxgiCatalog.h"
#include "Game/AudioSesCatalog.h"
#include "Utils/Global.h"
#include "Utils/Hook.h"
#include "Utils/SrwLock.h"
#include "OverlayDrawStats.h"
#include "RgbReadback.h"
#include "FpsConfig.h"
#include "FrameRate.h"
#include "InitGuard.h"
#include "KeyToggle.h"
#include "OverlayRelease.h"
#include "WindowProcHook.h"

#include <wrl/client.h>

#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <new>
#include <chrono>
#include <clocale>
#include <filesystem>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* expression, const char* file, int line)
    {
        if (condition)
            return;

        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
        ++g_failures;
    }

#define CHECK_ZERO_INIT(type, init)                                                                 \
    do                                                                                              \
    {                                                                                               \
        type value;                                                                                 \
        std::memset(&value, 0xAB, sizeof(value));                                                   \
        init(&value);                                                                               \
        type zero;                                                                                  \
        std::memset(&zero, 0, sizeof(zero));                                                        \
        Check(std::memcmp(&value, &zero, sizeof(type)) == 0, #init " zeroes the structure",         \
              __FILE__, __LINE__);                                                                  \
    } while (0)

    PHYDRAHOOK_ENGINE MakeBareEngine()
    {
        return new (std::nothrow) HYDRAHOOK_ENGINE();
    }

    __declspec(noinline) int __stdcall StdTarget(int value)
    {
        volatile int sink = value;
        sink += 3;
        sink += 5;
        sink += 7;
        return sink;
    }

    __declspec(noinline) int __cdecl CdeclTarget(int value)
    {
        volatile int sink = value;
        sink += 11;
        sink += 13;
        return sink;
    }

    Hook<CallConvention::stdcall_t, int, int>* g_stdHook = nullptr;
    Hook<CallConvention::cdecl_t, int, int>* g_cdeclHook = nullptr;

    __declspec(noinline) int __stdcall StdDetour(int value)
    {
        return g_stdHook->call_orig(value) + 10;
    }

    using StdFn = int(__stdcall*)(int);
    StdFn g_suppressOrig = nullptr;

    __declspec(noinline) int __stdcall SuppressDetour(int value)
    {
        return g_suppressOrig(value) + 10;
    }

    __declspec(noinline) int __cdecl CdeclDetour(int value)
    {
        return g_cdeclHook->call_orig(value) + 20;
    }

    void TestInitHelpers()
    {
        HYDRAHOOK_ENGINE_CONFIG config;
        std::memset(&config, 0xAB, sizeof(config));
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        Check(config.Size == sizeof(config), "engine config initializer sets size", __FILE__, __LINE__);
        Check(config.Shutdown.DisableThreadQuitMonitoring == FALSE,
              "thread quit monitoring enabled by default", __FILE__, __LINE__);
        Check(config.Logging.IsEnabled == TRUE, "logging enabled by default", __FILE__, __LINE__);
        Check(config.Logging.FilePath != nullptr &&
              std::strcmp(config.Logging.FilePath, "%TEMP%\\HydraHook.log") == 0,
              "default log path", __FILE__, __LINE__);
        Check(config.CrashHandler.IsEnabled == FALSE, "crash handler opt-in", __FILE__, __LINE__);
        Check(config.CrashHandler.DumpDirectoryPath == nullptr, "dump path default", __FILE__, __LINE__);
        Check(config.CrashHandler.DumpType == HydraHookDumpTypeNormal, "dump type default", __FILE__, __LINE__);
        Check(config.CrashHandler.EvtCrashHandler == nullptr, "crash callback default", __FILE__, __LINE__);
        Check(config.Direct3D.HookDirect3D9 == FALSE, "d3d9 default off", __FILE__, __LINE__);
        Check(config.Direct3D.HookDirect3D10 == FALSE, "d3d10 default off", __FILE__, __LINE__);
        Check(config.Direct3D.HookDirect3D11 == FALSE, "d3d11 default off", __FILE__, __LINE__);
        Check(config.Direct3D.HookDirect3D12 == FALSE, "d3d12 default off", __FILE__, __LINE__);
        Check(config.EvtHydraHookGameHooked == nullptr, "game hooked default", __FILE__, __LINE__);

        auto* engine = reinterpret_cast<PHYDRAHOOK_ENGINE>(static_cast<uintptr_t>(0x10));
        auto* context = reinterpret_cast<void*>(static_cast<uintptr_t>(0x20));

        HYDRAHOOK_EVT_PRE_EXTENSION pre;
        std::memset(&pre, 0xAB, sizeof(pre));
        HYDRAHOOK_EVT_PRE_EXTENSION_INIT(&pre, engine, context);
        Check(pre.Engine == engine && pre.Context == context, "pre extension init", __FILE__, __LINE__);

        HYDRAHOOK_EVT_POST_EXTENSION post;
        std::memset(&post, 0xAB, sizeof(post));
        HYDRAHOOK_EVT_POST_EXTENSION_INIT(&post, engine, context);
        Check(post.Engine == engine && post.Context == context, "post extension init", __FILE__, __LINE__);

        CHECK_ZERO_INIT(HYDRAHOOK_D3D9_EVENT_CALLBACKS, HYDRAHOOK_D3D9_EVENT_CALLBACKS_INIT);
        CHECK_ZERO_INIT(HYDRAHOOK_D3D10_EVENT_CALLBACKS, HYDRAHOOK_D3D10_EVENT_CALLBACKS_INIT);
        CHECK_ZERO_INIT(HYDRAHOOK_D3D11_EVENT_CALLBACKS, HYDRAHOOK_D3D11_EVENT_CALLBACKS_INIT);
        CHECK_ZERO_INIT(HYDRAHOOK_D3D12_EVENT_CALLBACKS, HYDRAHOOK_D3D12_EVENT_CALLBACKS_INIT);
        CHECK_ZERO_INIT(HYDRAHOOK_ARC_EVENT_CALLBACKS, HYDRAHOOK_ARC_EVENT_CALLBACKS_INIT);
    }

    void TestEngineHandles()
    {
        HYDRAHOOK_ENGINE_CONFIG config;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        config.Logging.IsEnabled = FALSE;

        Check(HydraHookEngineCreate(GetModuleHandleA(nullptr), nullptr, nullptr) ==
              HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "create rejects null config", __FILE__, __LINE__);
        const SIZE_T configSize = config.Size;
        config.Size = offsetof(HYDRAHOOK_ENGINE_CONFIG, Shutdown);
        Check(HydraHookEngineCreate(GetModuleHandleA(nullptr), &config, nullptr) ==
              HYDRAHOOK_ERROR_INVALID_ENGINE_CONFIG,
              "create rejects a config missing required fields", __FILE__, __LINE__);
        config.Size = configSize;
        Check(HydraHookEngineCreate(nullptr, &config, nullptr) == HYDRAHOOK_ERROR_GET_MODULE_HANDLE_FAILED,
              "create rejects null module", __FILE__, __LINE__);
        Check(HydraHookEngineCreate(reinterpret_cast<HMODULE>(static_cast<uintptr_t>(0x1)), &config, nullptr) ==
              HYDRAHOOK_ERROR_GET_MODULE_HANDLE_FAILED,
              "create rejects unknown module", __FILE__, __LINE__);
        Check(HydraHookEngineDestroy(nullptr) == HYDRAHOOK_ERROR_INVALID_HMODULE_HANDLE,
              "destroy rejects null module", __FILE__, __LINE__);
        Check(HydraHookEngineDestroy(reinterpret_cast<HMODULE>(static_cast<uintptr_t>(0x1))) ==
              HYDRAHOOK_ERROR_INVALID_HMODULE_HANDLE,
              "destroy rejects unknown module", __FILE__, __LINE__);

        Check(HydraHookEngineAllocCustomContext(nullptr, nullptr, 8) == HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "alloc rejects null engine", __FILE__, __LINE__);
        PHYDRAHOOK_ENGINE nullContextEngine = MakeBareEngine();
        Check(nullContextEngine != nullptr
              && HydraHookEngineAllocCustomContext(nullContextEngine, nullptr, 8) == HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "alloc rejects null context", __FILE__, __LINE__);
        delete nullContextEngine;
        Check(HydraHookEngineFreeCustomContext(nullptr) == HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "free rejects null engine", __FILE__, __LINE__);
        Check(HydraHookEngineGetCustomContext(nullptr) == nullptr, "get rejects null engine", __FILE__, __LINE__);

        PHYDRAHOOK_ENGINE engine = MakeBareEngine();
        Check(engine != nullptr, "bare engine allocated", __FILE__, __LINE__);
        if (!engine)
            return;

        void* first = nullptr;
        Check(HydraHookEngineAllocCustomContext(engine, &first, 16) == HYDRAHOOK_ERROR_NONE,
              "alloc context", __FILE__, __LINE__);
        Check(first != nullptr && first == HydraHookEngineGetCustomContext(engine), "context stored", __FILE__, __LINE__);
        auto* bytes = static_cast<unsigned char*>(first);
        bool zeroed = true;
        for (int i = 0; i < 16; ++i)
            zeroed = zeroed && bytes[i] == 0;
        Check(zeroed, "context zero-initialized", __FILE__, __LINE__);
        bytes[0] = 0x5A;

        void* second = nullptr;
        Check(HydraHookEngineAllocCustomContext(engine, &second, 8) == HYDRAHOOK_ERROR_NONE,
              "replacement alloc", __FILE__, __LINE__);
        Check(second != nullptr && second == HydraHookEngineGetCustomContext(engine),
              "replacement stored", __FILE__, __LINE__);
        Check(static_cast<unsigned char*>(second)[0] == 0, "replacement zero-initialized", __FILE__, __LINE__);

        Check(HydraHookEngineFreeCustomContext(engine) == HYDRAHOOK_ERROR_NONE, "free context", __FILE__, __LINE__);
        Check(HydraHookEngineGetCustomContext(engine) == nullptr, "context cleared", __FILE__, __LINE__);
        Check(HydraHookEngineFreeCustomContext(engine) == HYDRAHOOK_ERROR_NONE, "free is idempotent", __FILE__, __LINE__);

        HYDRAHOOK_D3D9_EVENT_CALLBACKS d3d9;
        HYDRAHOOK_D3D9_EVENT_CALLBACKS_INIT(&d3d9);
        HYDRAHOOK_D3D10_EVENT_CALLBACKS d3d10;
        HYDRAHOOK_D3D10_EVENT_CALLBACKS_INIT(&d3d10);
        HYDRAHOOK_D3D11_EVENT_CALLBACKS d3d11;
        HYDRAHOOK_D3D11_EVENT_CALLBACKS_INIT(&d3d11);
        HYDRAHOOK_D3D12_EVENT_CALLBACKS d3d12;
        HYDRAHOOK_D3D12_EVENT_CALLBACKS_INIT(&d3d12);
        HYDRAHOOK_ARC_EVENT_CALLBACKS arc;
        HYDRAHOOK_ARC_EVENT_CALLBACKS_INIT(&arc);

        HydraHookEngineSetD3D9EventCallbacks(nullptr, &d3d9);
        HydraHookEngineSetD3D10EventCallbacks(nullptr, &d3d10);
        HydraHookEngineSetD3D11EventCallbacks(nullptr, &d3d11);
        HydraHookEngineSetD3D12EventCallbacks(nullptr, &d3d12);
        HydraHookEngineSetARCEventCallbacks(nullptr, &arc);

        HydraHookEngineSetD3D11EventCallbacks(engine, &d3d11);
        Check(engine->EventsD3D11.EvtHydraHookD3D11PrePresent == nullptr, "null callback stored", __FILE__, __LINE__);

        Check(HydraHookEngineGetHandleFromD3D9Device(nullptr) == nullptr, "null d3d9 device", __FILE__, __LINE__);
        Check(HydraHookEngineGetHandleFromD3D9ExDevice(nullptr) == nullptr, "null d3d9ex device", __FILE__, __LINE__);
        Check(HydraHookEngineAreCallbacksDrained(nullptr) == FALSE, "null engine is not drained", __FILE__, __LINE__);
        engine->DrainIncomplete.store(true);
        Check(HydraHookEngineAreCallbacksDrained(engine) == FALSE, "incomplete drain reported", __FILE__, __LINE__);
        engine->DrainIncomplete.store(false);
        Check(HydraHookEngineAreCallbacksDrained(engine) == TRUE, "complete drain reported", __FILE__, __LINE__);
        Check(HydraHookEngineGetHandleFromD3D10SwapChain(nullptr) == nullptr, "null d3d10 swap chain", __FILE__, __LINE__);
        Check(HydraHookEngineGetHandleFromD3D10SwapChain(reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x10))) == nullptr,
              "untracked d3d10 swap chain", __FILE__, __LINE__);
        Check(HydraHookEngineGetD3D12CommandQueue(nullptr) == nullptr, "null d3d12 queue", __FILE__, __LINE__);
        using SetD3D12Callbacks = void (*)(PHYDRAHOOK_ENGINE, PHYDRAHOOK_D3D12_EVENT_CALLBACKS);
        using GetD3D12Queue = ID3D12CommandQueue* (*)(IDXGISwapChain*);
        const SetD3D12Callbacks setCallbacks = &HydraHookEngineSetD3D12EventCallbacks;
        const GetD3D12Queue getQueue = &HydraHookEngineGetD3D12CommandQueue;
        Check(setCallbacks != nullptr && getQueue != nullptr, "D3D12 exports have C linkage", __FILE__, __LINE__);

        HydraHookEngineLogDebug("unit-test %d", 1);
        HydraHookEngineLogInfo("unit-test %d", 2);
        HydraHookEngineLogWarning("unit-test %d", 3);
        HydraHookEngineLogError("unit-test %d", 4);

        delete engine;

        const std::string logPath = HydraHook::Core::Util::get_process_directory() + "HydraHook.log";
        WIN32_FILE_ATTRIBUTE_DATA before{};
        const BOOL existed = GetFileAttributesExA(logPath.c_str(), GetFileExInfoStandard, &before);

        HYDRAHOOK_ENGINE_CONFIG quiet;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&quiet);
        quiet.Logging.IsEnabled = FALSE;
        quiet.Logging.FilePath = nullptr;
        PHYDRAHOOK_ENGINE created = nullptr;
        const HYDRAHOOK_ERROR createdError = HydraHookEngineCreate(GetModuleHandleA(nullptr), &quiet, &created);
        Check(createdError == HYDRAHOOK_ERROR_NONE, "create with logging disabled", __FILE__, __LINE__);
        if (createdError == HYDRAHOOK_ERROR_NONE)
        {
            // One registered engine: lookups with an untracked identity fall back to it; null never does.
            const auto fakeDevice = reinterpret_cast<LPDIRECT3DDEVICE9>(static_cast<uintptr_t>(0x20));
            const auto fakeDeviceEx = reinterpret_cast<LPDIRECT3DDEVICE9EX>(static_cast<uintptr_t>(0x30));
            const auto fakeChain = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x40));
            Check(HydraHookEngineGetHandleFromD3D9Device(fakeDevice) == created, "d3d9 lookup falls back to the only engine", __FILE__, __LINE__);
            Check(HydraHookEngineGetHandleFromD3D9ExDevice(fakeDeviceEx) == created, "d3d9ex lookup falls back to the only engine", __FILE__, __LINE__);
            Check(HydraHookEngineGetHandleFromD3D10SwapChain(fakeChain) == created, "d3d10 lookup falls back to the only engine", __FILE__, __LINE__);
            Check(HydraHookEngineGetHandleFromD3D9Device(nullptr) == nullptr, "null d3d9 device never matches", __FILE__, __LINE__);
            Check(HydraHookEngineGetHandleFromD3D9ExDevice(nullptr) == nullptr, "null d3d9ex device never matches", __FILE__, __LINE__);
            Check(HydraHookEngineGetHandleFromD3D10SwapChain(nullptr) == nullptr, "null d3d10 swap chain never matches", __FILE__, __LINE__);

            std::string longMessage(300, 'A');
            HydraHookEngineLogInfo("%s", longMessage.c_str());
            const auto disabledLogger = spdlog::get("HYDRAHOOK");
            Check(disabledLogger && disabledLogger->level() == spdlog::level::off,
                  "disabled logging leaves the logger level off", __FILE__, __LINE__);
            Check(HydraHookEngineUnhook(created) == HYDRAHOOK_ERROR_NONE, "unhook disabled logger", __FILE__, __LINE__);
            Check(HydraHookEngineDestroy(GetModuleHandleA(nullptr)) == HYDRAHOOK_ERROR_NONE,
                  "destroy disabled logger", __FILE__, __LINE__);
            HookActivityTracker::reset();
        }

        PHYDRAHOOK_ENGINE live = nullptr;
        HYDRAHOOK_ENGINE_CONFIG liveConfig;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&liveConfig);
        liveConfig.Logging.IsEnabled = FALSE;
        const HMODULE self = GetModuleHandleA(nullptr);
        Check(HydraHookEngineCreate(self, &liveConfig, &live) == HYDRAHOOK_ERROR_NONE,
              "create before the worker exits", __FILE__, __LINE__);
        if (live != nullptr)
        {
            const HYDRAHOOK_ERROR firstDestroy = HydraHookEngineDestroy(self);
            if (firstDestroy == HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE)
            {
                Check(HydraHookEngineUnhook(live) == HYDRAHOOK_ERROR_NONE,
                      "unhook engine retained by destroy", __FILE__, __LINE__);
                Check(HydraHookEngineDestroy(self) == HYDRAHOOK_ERROR_NONE,
                      "destroy after the retained worker exits", __FILE__, __LINE__);
            }
            else
            {
                Check(firstDestroy == HYDRAHOOK_ERROR_NONE,
                      "destroy of a worker that had already exited", __FILE__, __LINE__);
            }
            HookActivityTracker::reset();
        }

        WIN32_FILE_ATTRIBUTE_DATA after{};
        const BOOL existsAfter = GetFileAttributesExA(logPath.c_str(), GetFileExInfoStandard, &after);
        if (!existed)
        {
            Check(!existsAfter, "disabled logging creates no log file", __FILE__, __LINE__);
        }
        else
        {
            Check(existsAfter
                  && CompareFileTime(&before.ftLastWriteTime, &after.ftLastWriteTime) == 0,
                  "disabled logging does not rewrite the log file", __FILE__, __LINE__);
        }
    }

    void TestHooks()
    {
        const int stdOriginal = StdTarget(4);
        {
            Hook<CallConvention::stdcall_t, int, int> hook;
            g_stdHook = &hook;
            Check(!hook.is_applied(), "stdcall hook starts unapplied", __FILE__, __LINE__);
            hook.apply(reinterpret_cast<size_t>(&StdTarget), &StdDetour);
            Check(hook.is_applied(), "stdcall hook applied", __FILE__, __LINE__);
            bool doubleApplyThrew = false;
            try
            {
                hook.apply(reinterpret_cast<size_t>(&StdTarget), &StdDetour);
            }
            catch (const HydraHook::Core::Exceptions::DetourException&)
            {
                doubleApplyThrew = true;
            }
            Check(doubleApplyThrew, "second apply is rejected", __FILE__, __LINE__);
            Check(hook.is_applied(), "rejected apply leaves the hook applied", __FILE__, __LINE__);
            Check(StdTarget(4) == stdOriginal + 10, "stdcall detour invoked", __FILE__, __LINE__);
            Check(hook.call_orig(4) == stdOriginal, "stdcall call_orig", __FILE__, __LINE__);
            Check(hook.remove_nothrow(), "stdcall remove_nothrow", __FILE__, __LINE__);
            Check(!hook.is_applied(), "stdcall hook removed", __FILE__, __LINE__);
            Check(hook.remove_nothrow(), "stdcall remove_nothrow is idempotent", __FILE__, __LINE__);
            Check(StdTarget(4) == stdOriginal, "stdcall target restored", __FILE__, __LINE__);
            g_stdHook = nullptr;
        }

        const int cdeclOriginal = CdeclTarget(4);
        {
            Hook<CallConvention::cdecl_t, int, int> hook;
            g_cdeclHook = &hook;
            hook.apply(reinterpret_cast<size_t>(&CdeclTarget), &CdeclDetour);
            Check(hook.is_applied(), "cdecl hook applied", __FILE__, __LINE__);
            Check(CdeclTarget(4) == cdeclOriginal + 20, "cdecl detour invoked", __FILE__, __LINE__);
            Check(hook.call_orig(4) == cdeclOriginal, "cdecl call_orig", __FILE__, __LINE__);
            hook.remove();
            Check(!hook.is_applied(), "cdecl hook removed", __FILE__, __LINE__);
            hook.remove();
            Check(!hook.is_applied(), "remove on an unapplied hook is a no-op", __FILE__, __LINE__);
            g_cdeclHook = nullptr;
        }

        {
            Hook<CallConvention::stdcall_t, int, int> hook;
            g_stdHook = &hook;
            hook.apply(reinterpret_cast<size_t>(&StdTarget), &StdDetour);
            Check(StdTarget(1) == StdTarget(1), "detour stable", __FILE__, __LINE__);
            g_stdHook = nullptr;
        }
        Check(StdTarget(4) == stdOriginal, "RAII teardown restored stdcall target", __FILE__, __LINE__);

        {
            using StdHook = Hook<CallConvention::stdcall_t, int, int>;
            alignas(StdHook) unsigned char storage[sizeof(StdHook)];
            auto* hook = new (storage) StdHook();
            hook->apply(reinterpret_cast<size_t>(&StdTarget), &SuppressDetour);
            g_suppressOrig = hook->original();
            g_hookDestructorDetachSuppressed = true;
            hook->~StdHook();
            const int suppressed = StdTarget(4);
            g_hookDestructorDetachSuppressed = false;
            Check(suppressed == stdOriginal + 10, "suppressed destructor leaves the detour", __FILE__, __LINE__);
            void* trampoline = reinterpret_cast<void*>(g_suppressOrig);
            const LONG begun = DetourTransactionBegin();
            Check(begun == NO_ERROR, "begin detach of suppressed hook", __FILE__, __LINE__);
            if (begun == NO_ERROR)
            {
                const LONG updated = DetourUpdateThread(GetCurrentThread());
                const LONG detached = updated == NO_ERROR
                    ? DetourDetach(&trampoline, reinterpret_cast<void*>(&SuppressDetour))
                    : updated;
                const LONG committed = detached == NO_ERROR ? DetourTransactionCommit() : DetourTransactionAbort();
                Check(updated == NO_ERROR, "update thread for suppressed hook", __FILE__, __LINE__);
                Check(detached == NO_ERROR, "detach suppressed hook from saved trampoline", __FILE__, __LINE__);
                Check(committed == NO_ERROR, "commit detach of suppressed hook", __FILE__, __LINE__);
            }
            Check(StdTarget(4) == stdOriginal, "saved trampoline clears a suppressed detour", __FILE__, __LINE__);
            new (storage) StdHook();
            hook->~StdHook();
            g_suppressOrig = nullptr;
        }
    }

    void TestActivityTracker()
    {
        Check(HookActivityTracker::s_active.load() == 0, "tracker starts idle", __FILE__, __LINE__);
        Check(HookActivityTracker::drain(0), "drain is immediate when idle", __FILE__, __LINE__);

        {
            HookActivityTracker::Guard outer;
            Check(outer.invoke, "guard invokes before shutdown", __FILE__, __LINE__);
            Check(HookActivityTracker::s_active.load() == 1, "one guard held", __FILE__, __LINE__);
            {
                HookActivityTracker::Guard inner;
                Check(HookActivityTracker::s_active.load() == 2, "nested guards", __FILE__, __LINE__);
            }
            Check(HookActivityTracker::s_active.load() == 1, "inner guard released", __FILE__, __LINE__);
        }
        Check(HookActivityTracker::s_active.load() == 0, "guards released", __FILE__, __LINE__);

        std::atomic<bool> release{false};
        std::atomic<bool> entered{false};
        std::thread held([&]()
        {
            HookActivityTracker::Guard guard;
            entered.store(true);
            while (!release.load())
                SwitchToThread();
        });

        while (!entered.load())
            SwitchToThread();

        Check(!HookActivityTracker::drain(50), "drain times out while a guard is held", __FILE__, __LINE__);
        release.store(true);
        held.join();

        std::atomic<bool> waiting{false};
        std::thread worker([&]()
        {
            HookActivityTracker::Guard guard;
            waiting.store(true);
            Sleep(200);
        });
        while (!waiting.load())
            SwitchToThread();
        Check(HookActivityTracker::drain(2000), "drain waits for the worker thread", __FILE__, __LINE__);
        worker.join();
        Check(HookActivityTracker::s_active.load() == 0, "worker released the guard", __FILE__, __LINE__);
    }

    void TestUtilities()
    {
        const std::string expanded = HydraHook::Core::Util::expand_environment_variables("%SystemRoot%");
        Check(expanded.find("Windows") != std::string::npos || expanded.find("WINDOWS") != std::string::npos,
              "SystemRoot expanded", __FILE__, __LINE__);
        Check(!expanded.empty() && expanded.back() != '\0', "expanded string has no trailing NUL", __FILE__, __LINE__);
        Check(expanded.find('\0') == std::string::npos, "expanded string size excludes the NUL", __FILE__, __LINE__);

        const std::string processDir = HydraHook::Core::Util::get_process_directory();
        Check(!processDir.empty(), "process directory", __FILE__, __LINE__);
        Check(processDir.back() == '\\' || processDir.back() == '/', "process directory separator", __FILE__, __LINE__);

        const std::string moduleDir = HydraHook::Core::Util::get_module_directory(GetModuleHandleA("kernel32.dll"));
        Check(!moduleDir.empty(), "module directory", __FILE__, __LINE__);
        Check(moduleDir.back() == '\\' || moduleDir.back() == '/', "module directory separator", __FILE__, __LINE__);

        const std::string image = HydraHook::Core::Util::process_name();
        Check(!image.empty(), "process name", __FILE__, __LINE__);
    }

    void TestExceptions()
    {
        const HydraHook::Core::Exceptions::DXAPIException dx("device failed", E_FAIL);
        Check(dx.hresult() == E_FAIL, "HRESULT preserved", __FILE__, __LINE__);
        Check(std::strstr(dx.what(), "device failed") != nullptr, "DXAPI message preserved", __FILE__, __LINE__);

        const HydraHook::Core::Exceptions::SehException seh(EXCEPTION_ACCESS_VIOLATION, nullptr);
        Check(seh.code() == EXCEPTION_ACCESS_VIOLATION, "SEH code preserved", __FILE__, __LINE__);
        Check(seh.exception_pointers() == nullptr, "SEH pointers preserved", __FILE__, __LINE__);
    }

    void TestCrashHandler()
    {
        PHYDRAHOOK_ENGINE engine = MakeBareEngine();
        Check(engine != nullptr, "crash-handler engine", __FILE__, __LINE__);
        if (!engine)
            return;

        HydraHookCrashHandlerInstall(nullptr);
        HydraHookCrashHandlerUninstall(engine);

        HydraHookCrashHandlerInstall(engine);
        HydraHookCrashHandlerInstall(engine);
        Check(HydraHookCrashHandlerActiveOwnerForTest() == engine, "first install owns the snapshot", __FILE__, __LINE__);
        HydraHookCrashHandlerUninstall(engine);
        Check(HydraHookCrashHandlerActiveOwnerForTest() == engine, "second registration is promoted", __FILE__, __LINE__);
        HydraHookCrashHandlerUninstall(engine);
        Check(HydraHookCrashHandlerActiveOwnerForTest() == nullptr, "last uninstall clears the snapshot", __FILE__, __LINE__);
        HydraHookCrashHandlerUninstall(engine);

        HydraHookCrashHandlerInstall(engine);
        HydraHookCrashHandlerUninstall(engine);

        HydraHookCrashHandlerInstallThreadSEH();
        bool caught = false;
        try
        {
            RaiseException(0xE0001234, 0, 0, nullptr);
        }
        catch (const HydraHook::Core::Exceptions::SehException& ex)
        {
            caught = ex.code() == 0xE0001234;
        }
        Check(caught, "SEH translator raises SehException", __FILE__, __LINE__);

        PHYDRAHOOK_ENGINE other = MakeBareEngine();
        Check(other != nullptr, "second crash-handler engine", __FILE__, __LINE__);
        if (other)
        {
            HydraHookCrashHandlerInstall(engine);
            HydraHookCrashHandlerUninstall(other);
            Check(HydraHookCrashHandlerActiveOwnerForTest() == engine, "unregistered uninstall keeps the owner", __FILE__, __LINE__);
            HydraHookCrashHandlerInstall(other);
            Check(HydraHookCrashHandlerActiveOwnerForTest() == engine, "first engine stays active", __FILE__, __LINE__);
            HydraHookCrashHandlerUninstall(engine);
            Check(HydraHookCrashHandlerActiveOwnerForTest() == other, "surviving engine is promoted", __FILE__, __LINE__);
            HydraHookCrashHandlerUninstall(other);
            Check(HydraHookCrashHandlerActiveOwnerForTest() == nullptr, "final uninstall clears the snapshot", __FILE__, __LINE__);
            delete other;
        }

        delete engine;
    }

    void TestFrameRate()
    {
        FrameRate frameRate;
        const auto start = FrameRate::Clock::time_point{};

        Check(frameRate.Sample(start), "first sample warms up", __FILE__, __LINE__);
        Check(frameRate.AverageMilliseconds() == 0.0, "warm-up has no average", __FILE__, __LINE__);
        Check(!frameRate.Sample(start + std::chrono::milliseconds(100)), "inside the window", __FILE__, __LINE__);
        Check(!frameRate.Sample(start + std::chrono::milliseconds(499)), "just under 500 ms", __FILE__, __LINE__);
        Check(frameRate.Sample(start + std::chrono::milliseconds(500)), "500 ms window elapsed", __FILE__, __LINE__);
        Check(frameRate.AverageMilliseconds() > 166.0 && frameRate.AverageMilliseconds() < 167.0,
              "average is elapsed/intervals", __FILE__, __LINE__);

        Check(frameRate.Sample(start + std::chrono::milliseconds(500) + std::chrono::seconds(2)),
              "two second pause resets", __FILE__, __LINE__);
        Check(frameRate.AverageMilliseconds() == 0.0, "reset clears the average", __FILE__, __LINE__);
    }

    void TestKeyToggle()
    {
        KeyToggle key;
        Check(!key.Update(false), "idle key does not toggle", __FILE__, __LINE__);
        Check(key.Update(true), "press toggles", __FILE__, __LINE__);
        Check(!key.Update(true), "held key does not repeat", __FILE__, __LINE__);
        Check(!key.Update(false), "release does not toggle", __FILE__, __LINE__);
        Check(key.Update(true), "next press toggles again", __FILE__, __LINE__);
        key.Reset();
        Check(key.Update(true), "press after reset toggles again", __FILE__, __LINE__);

        // Two chords on one primary key. Each detector sees the same snapshot.
        KeyToggle plain;
        KeyToggle shifted;
        Check(plain.Update(true, 0, 0), "F12 press toggles the plain binding", __FILE__, __LINE__);
        Check(!shifted.Update(true, 0, kKeyModShift), "F12 press does not toggle Shift+F12", __FILE__, __LINE__);
        Check(!plain.Update(true, 0, 0), "held F12 does not repeat", __FILE__, __LINE__);
        Check(!shifted.Update(true, 0, kKeyModShift), "held F12 still does not match Shift+F12", __FILE__, __LINE__);
        Check(!plain.Update(false, 0, 0), "F12 release does not toggle", __FILE__, __LINE__);
        Check(!shifted.Update(false, 0, kKeyModShift), "F12 release does not toggle the chord", __FILE__, __LINE__);

        Check(!plain.Update(true, kKeyModShift, 0), "Shift+F12 does not toggle the plain binding", __FILE__, __LINE__);
        Check(shifted.Update(true, kKeyModShift, kKeyModShift), "Shift+F12 toggles the chord", __FILE__, __LINE__);
        Check(!plain.Update(true, 0, 0), "releasing Shift while F12 is held does not toggle F12", __FILE__, __LINE__);
        Check(!shifted.Update(true, 0, kKeyModShift), "releasing Shift while F12 is held does not toggle Shift+F12", __FILE__, __LINE__);
        Check(!plain.Update(false, 0, 0), "F12 release after Shift does not toggle", __FILE__, __LINE__);
        Check(!shifted.Update(false, 0, kKeyModShift), "F12 release after Shift does not toggle the chord", __FILE__, __LINE__);

        plain.Reset();
        shifted.Reset();
        Check(plain.Update(true, 0, 0), "F12 press after reset toggles the plain binding", __FILE__, __LINE__);
        Check(!shifted.Update(true, 0, kKeyModShift), "F12 press after reset does not arm Shift+F12", __FILE__, __LINE__);
        Check(!plain.Update(true, kKeyModShift, 0), "adding Shift does not toggle F12 again", __FILE__, __LINE__);
        Check(!shifted.Update(true, kKeyModShift, kKeyModShift), "adding Shift after F12 is down does not toggle Shift+F12", __FILE__, __LINE__);

        KeyToggle exact;
        Check(!exact.Update(true, kKeyModCtrl, 0), "Ctrl+F12 does not match F12", __FILE__, __LINE__);
        Check(!exact.Update(true, 0, 0), "releasing Ctrl while F12 is held does not toggle F12", __FILE__, __LINE__);
        exact.Reset();
        Check(exact.Update(true, 0, 0), "F12 toggles after the extra modifier is forgotten", __FILE__, __LINE__);
    }

    void TestFpsConfig()
    {
        // Defaults and round trip.
        FpsConfig defaults;
        Check(defaults.corner == FpsCorner::TopLeft && defaults.scalePercent == 100 && defaults.showCounter,
              "defaults", __FILE__, __LINE__);
        Check(defaults.counterKey == kDefaultCounterKey && defaults.counterKey.vk == VK_F12 && defaults.counterKey.modifiers == 0,
              "counter key defaults to F12", __FILE__, __LINE__);
        Check(defaults.menuKey == kDefaultMenuKey && defaults.menuKey.vk == VK_F12 && defaults.menuKey.modifiers == kKeyModShift,
              "menu key defaults to Shift+F12", __FILE__, __LINE__);

        FpsConfig written;
        written.corner = FpsCorner::BottomRight;
        written.scalePercent = 175;
        written.showCounter = false;
        written.counterKey = { kKeyModCtrl, static_cast<uint8_t>('P') };
        written.menuKey = { static_cast<uint8_t>(kKeyModAlt | kKeyModShift), VK_F1 };
        char text[512];
        const size_t length = FormatFpsConfig(written, text, sizeof(text));
        Check(length > 0, "format fits the buffer", __FILE__, __LINE__);
        char tiny[8];
        Check(FormatFpsConfig(written, tiny, sizeof(tiny)) == 0, "format reports a short buffer", __FILE__, __LINE__);
        FpsConfig parsed;
        ParseFpsConfig(text, length, parsed);
        Check(parsed == written, "format and parse round trip", __FILE__, __LINE__);

        // Locale changes must not alter the format.
        const std::string previousLocale = std::setlocale(LC_ALL, nullptr);
        std::setlocale(LC_ALL, "de-DE");
        char localized[512];
        const size_t localizedLength = FormatFpsConfig(written, localized, sizeof(localized));
        std::setlocale(LC_ALL, previousLocale.c_str());
        Check(localizedLength == length && std::memcmp(localized, text, length) == 0,
              "format ignores the C locale", __FILE__, __LINE__);

        // Tolerant parsing: comments, sections, whitespace, case, CRLF, unknown keys.
        const char messy[] = "; c\n[Section]\n  corner =  topright \r\n# x\nUnknown=1\nSCALEPERCENT=9999\nShowCounter=0\ncounterkey = shift + f12\nMenuKey=None";
        FpsConfig messyConfig;
        ParseFpsConfig(messy, sizeof(messy) - 1, messyConfig);
        Check(messyConfig.corner == FpsCorner::TopRight, "corner parsed case-insensitively", __FILE__, __LINE__);
        Check(messyConfig.scalePercent == kFpsMaxScalePercent, "scale clamped high", __FILE__, __LINE__);
        Check(!messyConfig.showCounter, "ShowCounter parsed before the hotkey lines", __FILE__, __LINE__);
        Check(messyConfig.counterKey == kDefaultMenuKey, "counter chord parsed with spaces", __FILE__, __LINE__);
        Check(messyConfig.menuKey.vk == 0 && messyConfig.menuKey.modifiers == 0, "None disables a shortcut", __FILE__, __LINE__);

        const char bad[] = "Corner=Middle\nScalePercent=abc\nShowCounter=\nScalePercent=1\nCounterKey=Shift+None\nMenuKey=0x10\nCounterKey=Ctrl+\n";
        FpsConfig badConfig;
        ParseFpsConfig(bad, sizeof(bad) - 1, badConfig);
        Check(badConfig.corner == FpsCorner::TopLeft && badConfig.showCounter, "bad values keep defaults", __FILE__, __LINE__);
        Check(badConfig.scalePercent == kFpsMinScalePercent, "scale clamped low", __FILE__, __LINE__);
        Check(badConfig.counterKey == kDefaultCounterKey && badConfig.menuKey == kDefaultMenuKey,
              "invalid hotkeys keep defaults", __FILE__, __LINE__);

        struct HotkeySample
        {
            const char* text;
            uint8_t modifiers;
            uint8_t vk;
            const char* canonical;
        };
        const HotkeySample samples[] = {
            { "F12", 0, VK_F12, "F12" },
            { "shift+f12", kKeyModShift, VK_F12, "Shift+F12" },
            { "  Ctrl + Alt + Shift + F24 ", static_cast<uint8_t>(kKeyModCtrl | kKeyModAlt | kKeyModShift), VK_F24, "Ctrl+Alt+Shift+F24" },
            { "control+a", kKeyModCtrl, 'A', "Ctrl+A" },
            { "Numpad5", 0, VK_NUMPAD5, "Num5" },
            { "Num0", 0, VK_NUMPAD0, "Num0" },
            { "0xba", 0, 0xBA, "0xBA" },
            { "0x0D", 0, VK_RETURN, "Enter" },
            { "None", 0, 0, "None" },
            { "Space", 0, VK_SPACE, "Space" },
            { "Delete", 0, VK_DELETE, "Delete" },
            { "Left", 0, VK_LEFT, "Left" },
            { "Shift+Ctrl+F1", static_cast<uint8_t>(kKeyModCtrl | kKeyModShift), VK_F1, "Ctrl+Shift+F1" },
        };
        for (const HotkeySample& sample : samples)
        {
            FpsHotkey hotkey;
            Check(ParseFpsHotkey(sample.text, sample.text + std::strlen(sample.text), hotkey), sample.text, __FILE__, __LINE__);
            Check(hotkey.modifiers == sample.modifiers && hotkey.vk == sample.vk, "parsed hotkey fields", __FILE__, __LINE__);
            char canonical[40];
            const size_t canonicalLength = FormatFpsHotkey(hotkey, canonical, sizeof(canonical));
            Check(canonicalLength == std::strlen(sample.canonical) && std::strcmp(canonical, sample.canonical) == 0,
                  "hotkey formats canonically", __FILE__, __LINE__);
        }

        const char* rejected[] = {
            "", "Shift+None", "F25", "F0", "0x00", "0x10", "0xA0", "0xFF", "0x100", "Middle", "Ctrl+", "+F12",
            "Shift+Shift+F12", "F12+Shift", "None+F12", "Ctrl+Control+A", "  "
        };
        for (const char* rejectedText : rejected)
        {
            FpsHotkey rejectedKey = kDefaultCounterKey;
            Check(!ParseFpsHotkey(rejectedText, rejectedText + std::strlen(rejectedText), rejectedKey), rejectedText, __FILE__, __LINE__);
            Check(rejectedKey == kDefaultCounterKey, "rejected hotkey leaves the output unchanged", __FILE__, __LINE__);
        }

        char tinyKey[4];
        Check(FormatFpsHotkey(kDefaultMenuKey, tinyKey, sizeof(tinyKey)) == 0, "hotkey format reports a short buffer", __FILE__, __LINE__);
        const std::string hotkeyLocale = std::setlocale(LC_ALL, nullptr);
        std::setlocale(LC_ALL, "de-DE");
        char localizedKey[40];
        const size_t localizedKeyLength = FormatFpsHotkey(written.menuKey, localizedKey, sizeof(localizedKey));
        std::setlocale(LC_ALL, hotkeyLocale.c_str());
        char stableKey[40];
        const size_t stableKeyLength = FormatFpsHotkey(written.menuKey, stableKey, sizeof(stableKey));
        Check(localizedKeyLength == stableKeyLength && localizedKeyLength > 0
              && std::memcmp(localizedKey, stableKey, localizedKeyLength) == 0,
              "hotkey format ignores the C locale", __FILE__, __LINE__);

        const char onlyCounter[] = "CounterKey=Ctrl+P\n";
        FpsConfig onlyCounterConfig;
        ParseFpsConfig(onlyCounter, sizeof(onlyCounter) - 1, onlyCounterConfig);
        Check(onlyCounterConfig.counterKey.modifiers == kKeyModCtrl && onlyCounterConfig.counterKey.vk == 'P',
              "INI can override only the counter key", __FILE__, __LINE__);
        Check(onlyCounterConfig.menuKey == kDefaultMenuKey, "omitted menu key stays Shift+F12", __FILE__, __LINE__);
        onlyCounterConfig.scalePercent = 80;
        char savedKeys[512];
        const size_t savedKeysLength = FormatFpsConfig(onlyCounterConfig, savedKeys, sizeof(savedKeys));
        FpsConfig savedKeysConfig;
        ParseFpsConfig(savedKeys, savedKeysLength, savedKeysConfig);
        Check(savedKeysLength > 0 && savedKeysConfig == onlyCounterConfig, "save keeps the INI hotkey override", __FILE__, __LINE__);

        // Corner placement.
        const FpsCornerPlacement tl = ComputeFpsCornerPlacement(FpsCorner::TopLeft, 1920, 1080, 10);
        const FpsCornerPlacement tr = ComputeFpsCornerPlacement(FpsCorner::TopRight, 1920, 1080, 10);
        const FpsCornerPlacement bl = ComputeFpsCornerPlacement(FpsCorner::BottomLeft, 1920, 1080, 10);
        const FpsCornerPlacement br = ComputeFpsCornerPlacement(FpsCorner::BottomRight, 1920, 1080, 10);
        Check(tl.x == 10 && tl.y == 10 && tl.pivotX == 0 && tl.pivotY == 0, "top left", __FILE__, __LINE__);
        Check(tr.x == 1910 && tr.y == 10 && tr.pivotX == 1 && tr.pivotY == 0, "top right", __FILE__, __LINE__);
        Check(bl.x == 10 && bl.y == 1070 && bl.pivotX == 0 && bl.pivotY == 1, "bottom left", __FILE__, __LINE__);
        Check(br.x == 1910 && br.y == 1070 && br.pivotX == 1 && br.pivotY == 1, "bottom right", __FILE__, __LINE__);

        // File placement: first writable directory wins, then the file stays where it was found.
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        const std::wstring root = std::wstring(temp) + L"HydraHookFpsConfig" + std::to_wstring(GetCurrentProcessId());
        const std::wstring processDir = root + L"\\process\\";
        const std::wstring dllDir = root + L"\\dll\\";
        CreateDirectoryW(root.c_str(), nullptr);
        CreateDirectoryW((root + L"\\process").c_str(), nullptr);
        CreateDirectoryW((root + L"\\dll").c_str(), nullptr);

        {
            FpsConfigStore store;
            store.Init(processDir.c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            FpsConfig loaded;
            Check(!store.Load(loaded), "no file yet", __FILE__, __LINE__);
            Check(store.Save(written), "save succeeds", __FILE__, __LINE__);
            Check(std::wstring(store.ActivePath()) == processDir + L"HydraHook-FPS.ini", "saved to the process directory", __FILE__, __LINE__);
        }
        {
            FpsConfigStore store;
            store.Init(processDir.c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            FpsConfig loaded;
            Check(store.Load(loaded) && loaded == written, "loaded from the process directory", __FILE__, __LINE__);
        }
        DeleteFileW((processDir + L"HydraHook-FPS.ini").c_str());
        {
            // Process directory missing: falls back to the DLL directory.
            FpsConfigStore store;
            store.Init((root + L"\\missing\\").c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            Check(store.Save(written), "save falls back", __FILE__, __LINE__);
            Check(std::wstring(store.ActivePath()) == dllDir + L"HydraHook-FPS.ini", "saved to the DLL directory", __FILE__, __LINE__);
        }
        {
            FpsConfigStore store;
            store.Init(processDir.c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            FpsConfig loaded;
            Check(store.Load(loaded) && loaded == written, "loaded from the DLL directory", __FILE__, __LINE__);
            FpsConfig changed = written;
            changed.scalePercent = 80;
            Check(store.Save(changed), "save after load", __FILE__, __LINE__);
            Check(std::wstring(store.ActivePath()) == dllDir + L"HydraHook-FPS.ini", "save stays where the file was found", __FILE__, __LINE__);
        }
        DeleteFileW((dllDir + L"HydraHook-FPS.ini").c_str());
        {
            // A read-only file that was loaded: save fails instead of writing a file Load would ignore.
            const std::wstring locked = processDir + L"HydraHook-FPS.ini";
            FpsConfigStore seed;
            seed.Init(processDir.c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            seed.Save(written);
            SetFileAttributesW(locked.c_str(), FILE_ATTRIBUTE_READONLY);
            FpsConfigStore store;
            store.Init(processDir.c_str(), dllDir.c_str(), L"HydraHook-FPS.ini");
            FpsConfig loaded;
            Check(store.Load(loaded), "read-only file still loads", __FILE__, __LINE__);
            Check(!store.Save(written), "failed write is not redirected", __FILE__, __LINE__);
            Check(GetFileAttributesW((dllDir + L"HydraHook-FPS.ini").c_str()) == INVALID_FILE_ATTRIBUTES,
                  "no shadow file in the DLL directory", __FILE__, __LINE__);
            SetFileAttributesW(locked.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(locked.c_str());
        }
        RemoveDirectoryW((root + L"\\process").c_str());
        RemoveDirectoryW((root + L"\\dll").c_str());
        RemoveDirectoryW(root.c_str());
    }

    void TestResettableInitGuard()
    {
        {
            ResettableInitGuard guard;
            int calls = 0;
            auto init = [&]() { ++calls; return true; };
            Check(guard.EnsureInitialized(init), "init succeeds", __FILE__, __LINE__);
            Check(guard.EnsureInitialized(init), "init stays latched", __FILE__, __LINE__);
            Check(calls == 1, "init runs once", __FILE__, __LINE__);
            guard.Reset();
            Check(guard.EnsureInitialized(init), "init runs after reset", __FILE__, __LINE__);
            Check(calls == 2, "reset allows re-init", __FILE__, __LINE__);
        }

        {
            ResettableInitGuard guard;
            int calls = 0;
            bool succeed = false;
            auto init = [&]() { ++calls; return succeed; };
            Check(!guard.EnsureInitialized(init), "failure reported", __FILE__, __LINE__);
            succeed = true;
            Check(!guard.EnsureInitialized(init), "failure latched like call_once", __FILE__, __LINE__);
            Check(calls == 1, "no retry without reset", __FILE__, __LINE__);
            guard.Reset();
            Check(guard.EnsureInitialized(init), "success after reset", __FILE__, __LINE__);
            Check(calls == 2, "reset re-executed init", __FILE__, __LINE__);
        }

        {
            ResettableInitGuard guard;
            int calls = 0;
            int failuresLeft = 2;
            auto init = [&]() { ++calls; return failuresLeft-- <= 0; };
            Check(!guard.EnsureInitialized(init, true), "retry mode fails 1", __FILE__, __LINE__);
            Check(!guard.EnsureInitialized(init, true), "retry mode fails 2", __FILE__, __LINE__);
            Check(guard.EnsureInitialized(init, true), "retry mode succeeds", __FILE__, __LINE__);
            Check(guard.EnsureInitialized(init, true), "retry mode latches", __FILE__, __LINE__);
            Check(calls == 3, "retry mode ran until success", __FILE__, __LINE__);
            guard.Reset();
            failuresLeft = 0;
            Check(guard.EnsureInitialized(init, true), "retry mode re-inits after reset", __FILE__, __LINE__);
            Check(calls == 4, "reset re-executed retry-mode init", __FILE__, __LINE__);
        }

        {
            ResettableInitGuard guard;
            std::atomic<int> calls{0};
            std::atomic<bool> go{false};
            std::thread threads[8];
            for (auto& t : threads)
            {
                t = std::thread([&]()
                {
                    while (!go.load())
                        SwitchToThread();
                    guard.EnsureInitialized([&]() { ++calls; Sleep(20); return true; });
                });
            }
            go.store(true);
            for (auto& t : threads)
                t.join();
            Check(calls.load() == 1, "concurrent callers init exactly once", __FILE__, __LINE__);
        }
    }

    std::atomic<int> g_origMessages{0};
    std::atomic<int> g_origDestroy{0};
    std::atomic<int> g_origNcDestroy{0};
    std::atomic<int> g_handlerCalls{0};
    std::atomic<int> g_errorCalls{0};
    std::atomic<LRESULT> g_reentrantResult{-1};
    std::atomic<int> g_beforeDispatchPhase{0};
    std::atomic<int> g_origUnhookDrained{-1};
    std::atomic<int> g_handlerUnhookDrained{-1};
    HANDLE g_stalledHandlerEntered = nullptr;
    HANDLE g_stalledHandlerRelease = nullptr;

    void TestBeforeDispatch(UINT msg)
    {
        if (msg != WM_APP + 1 || g_beforeDispatchPhase.load() != 1)
            return;
        g_beforeDispatchPhase.store(2);
        while (g_beforeDispatchPhase.load() == 2)
            SwitchToThread();
    }

    LRESULT CALLBACK TestOrigProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        ++g_origMessages;
        switch (msg)
        {
        case WM_APP + 1:
            return 0x1234;
        case WM_APP + 4:
        {
            // Simulate a host WNDPROC calling PostQuitMessage / ExitProcess and blocking
            // while the engine worker thread calls UnhookAll().
            std::thread worker([]()
            {
                g_origUnhookDrained.store(WindowProcHook::Instance().UnhookAll(500) ? 1 : 0);
            });
            worker.join();
            return 0x44;
        }
        case WM_APP + 9:
            DestroyWindow(hWnd);
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            ++g_origDestroy;
            break;
        case WM_NCDESTROY:
            ++g_origNcDestroy;
            break;
        }
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }

    LRESULT CALLBACK TestOuterProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    WNDPROC g_outerPrevious = nullptr;

    LRESULT CALLBACK TestOuterProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        return CallWindowProcW(g_outerPrevious, hWnd, msg, wParam, lParam);
    }

    LRESULT TestHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        (void)wParam;
        (void)lParam;
        ++g_handlerCalls;
        if (msg == WM_APP + 2)
            return 0x77;
        if (msg == WM_APP + 3)
            g_reentrantResult = SendMessageW(hWnd, WM_APP + 1, 0, 0);
        if (msg == WM_APP + 5)
        {
            g_handlerUnhookDrained.store(WindowProcHook::Instance().UnhookAll(500) ? 1 : 0);
            return 0x55;
        }
        if (msg == WM_APP + 6)
        {
            if (g_stalledHandlerEntered)
                SetEvent(g_stalledHandlerEntered);
            if (g_stalledHandlerRelease)
                WaitForSingleObject(g_stalledHandlerRelease, 5000);
            return 0x66;
        }
        return 0;
    }

    void TestErrorLogger(const char*)
    {
        ++g_errorCalls;
    }

    HWND MakeTestWindow()
    {
        static bool registered = false;
        if (!registered)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = TestOrigProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"HydraHookWndProcTest";
            RegisterClassW(&wc);
            registered = true;
        }
        return CreateWindowExW(0, L"HydraHookWndProcTest", L"t", WS_OVERLAPPED, 0, 0, 16, 16,
                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }

    void TestWindowProcHook()
    {
        auto& hook = WindowProcHook::Instance();
        hook.SetErrorLogger(TestErrorLogger);
        hook.SetMessageHandler(TestHandler);

        // Input validation
        Check(!hook.Hook(nullptr), "hook rejects null window", __FILE__, __LINE__);
        Check(g_errorCalls.load() == 1, "null window logged", __FILE__, __LINE__);
        HWND dead = MakeTestWindow();
        DestroyWindow(dead);
        Check(!hook.Hook(dead), "hook rejects destroyed window", __FILE__, __LINE__);
        Check(g_errorCalls.load() == 2, "destroyed window logged", __FILE__, __LINE__);

        // Interception and forwarding
        HWND w1 = MakeTestWindow();
        Check(w1 != nullptr, "test window created", __FILE__, __LINE__);
        Check(hook.Hook(w1), "hook window", __FILE__, __LINE__);
        Check(hook.Hook(w1), "duplicate hook is idempotent", __FILE__, __LINE__);
        Check(hook.HookedCount() == 1 && hook.IsHooked(w1), "single tracked window", __FILE__, __LINE__);
        Check(GetWindowLongPtrW(w1, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(&TestOrigProc),
              "dispatcher installed", __FILE__, __LINE__);

        g_handlerCalls = 0;
        g_origMessages = 0;
        Check(SendMessageW(w1, WM_APP + 1, 0, 0) == 0x1234, "unhandled message forwarded to original", __FILE__, __LINE__);
        Check(g_handlerCalls.load() == 1 && g_origMessages.load() == 1, "handler then original", __FILE__, __LINE__);
        g_origMessages = 0;
        Check(SendMessageW(w1, WM_APP + 2, 0, 0) == 0x77, "handler result short-circuits", __FILE__, __LINE__);
        Check(g_origMessages.load() == 0, "original skipped when handled", __FILE__, __LINE__);

        // Re-entrant SendMessage from the handler
        g_reentrantResult = -1;
        SendMessageW(w1, WM_APP + 3, 0, 0);
        Check(g_reentrantResult.load() == 0x1234, "re-entrant send does not deadlock", __FILE__, __LINE__);

        // Independent windows, selective unhook
        HWND w2 = MakeTestWindow();
        Check(hook.Hook(w2), "hook second window", __FILE__, __LINE__);
        Check(hook.HookedCount() == 2, "two tracked windows", __FILE__, __LINE__);
        Check(hook.Unhook(w1), "unhook restores", __FILE__, __LINE__);
        Check(GetWindowLongPtrW(w1, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOrigProc),
              "original restored", __FILE__, __LINE__);
        Check(!hook.IsHooked(w1) && hook.IsHooked(w2), "second window untouched", __FILE__, __LINE__);
        g_handlerCalls = 0;
        SendMessageW(w1, WM_APP + 1, 0, 0);
        Check(g_handlerCalls.load() == 0, "unhooked window bypasses handler", __FILE__, __LINE__);

        // Handler with user data receives the registered pointer and replaces the plain handler
        {
            static std::atomic<void*> seenUserData{ nullptr };
            int marker = 0;
            seenUserData = nullptr;
            hook.SetMessageHandler([](void* userData, HWND, UINT msg, WPARAM, LPARAM param, bool& consumed) -> LRESULT
            {
                consumed = IsOverlayInput(msg, param);
                if (msg != WM_APP + 20)
                    return 0;
                seenUserData = userData;
                return 0x55;
            }, &marker);
            OverlayInputState ownership;
            ownership.Publish(ownership.Snapshot(), true, true);
            const auto stalled = ownership.Snapshot();
            ownership.Close();
            ownership.Publish(stalled, true, true);
            Check(!ownership.Accepts() && !ownership.OwnsInput() &&
                  OverlayInputState::CloseRequested(ownership.Snapshot()),
                  "stalled Present cannot reverse shortcut", __FILE__, __LINE__);
            Check(ownership.Publish(ownership.Snapshot(), false, false),
                  "resumed frame finishes the release", __FILE__, __LINE__);
            ownership.Publish(stalled, true, true);
            Check(!ownership.Accepts(), "retired frame cannot restore input after release", __FILE__, __LINE__);
            ownership.Publish(ownership.Snapshot(), true, true);
            Check(ownership.OwnsInput(), "new frame can reopen panel", __FILE__, __LINE__);
            DeferredKeyReleases releases;
            releases.Queue(VK_RETURN, 0x001C0001);
            releases.Queue(VK_RETURN, 0x011C0001);
            unsigned delivered = 0;
            releases.Drain([&](WPARAM key, LPARAM flags) {
                Check(key == VK_RETURN && (flags & 0x00FF0000) == 0x001C0000,
                      "deferred key and scan code preserved", __FILE__, __LINE__);
                delivered |= (flags & (1L << 24)) ? 2u : 1u;
            });
            Check(delivered == 3, "main and keypad Enter released independently", __FILE__, __LINE__);
            releases.Drain([](WPARAM, LPARAM) {
                Check(false, "deferred key released only once", __FILE__, __LINE__);
            });
            OverlayKeyOwnership keys;
            Check(!keys.Filter(WM_KEYUP, 'B', 0, true) && !keys.Filter(WM_RBUTTONUP, 0, 0, true),
                  "game releases from before hook installation", __FILE__, __LINE__);
            Check(keys.Filter(WM_KEYDOWN, 'B', 1L << 30, true) && !keys.Filter(WM_KEYUP, 'B', 0, true),
                  "repeat of a pre-hook press preserves the game release", __FILE__, __LINE__);
            Check(!keys.Filter(WM_KEYDOWN, VK_SHIFT, 0, false) && !keys.Filter(WM_KEYUP, VK_SHIFT, 0, true),
                  "release a game modifier held when controls opened", __FILE__, __LINE__);
            Check(keys.Filter(WM_KEYDOWN, VK_RETURN, 0, true) && keys.Filter(WM_KEYUP, VK_RETURN, 0, false),
                  "a panel key release stays suppressed after closing", __FILE__, __LINE__);
            Check(!keys.Filter(WM_LBUTTONDOWN, 0, 0, false) && !keys.Filter(WM_LBUTTONUP, 0, 0, true),
                  "game mouse release after opening", __FILE__, __LINE__);
            Check(keys.Filter(WM_XBUTTONDBLCLK, MAKEWPARAM(0, XBUTTON2), 0, true) &&
                  !keys.Filter(WM_KILLFOCUS, 0, 0, true) &&
                  keys.Filter(WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), 0, false),
                  "panel X button release after closing", __FILE__, __LINE__);
            Check(keys.Filter(WM_KEYDOWN, 'A', 0, true) && !keys.Filter(WM_KILLFOCUS, 0, 0, false) &&
                  keys.Filter(WM_KEYUP, 'A', 0, false), "focus loss preserves release", __FILE__, __LINE__);
            RAWINPUT packet{};
            packet.header.dwType = RIM_TYPEKEYBOARD;
            packet.data.keyboard.VKey = VK_RETURN;
            packet.data.keyboard.Flags = RI_KEY_BREAK;
            Check(!keys.FilterRaw(packet, true), "pre-hook raw key release", __FILE__, __LINE__);
            for (const bool panel : {false, true})
            {
                packet.data.keyboard.Flags = RI_KEY_E0;
                Check(keys.FilterRaw(packet, panel) == panel, "raw key down", __FILE__, __LINE__);
                packet.data.keyboard.Flags |= RI_KEY_BREAK;
                Check(keys.FilterRaw(packet, !panel) == panel, "raw key release", __FILE__, __LINE__);
            }
            packet = {};
            packet.header.dwType = RIM_TYPEMOUSE;
            packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_2_UP;
            Check(!keys.FilterRaw(packet, true), "pre-hook raw button release", __FILE__, __LINE__);
            for (const bool panel : {false, true})
            {
                packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_5_DOWN;
                Check(keys.FilterRaw(packet, panel) == panel, "raw button down", __FILE__, __LINE__);
                packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_5_UP;
                Check(keys.FilterRaw(packet, !panel) == panel, "raw button release", __FILE__, __LINE__);
            }
            for (const bool panel : {false, true})
            {
                packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_1_DOWN;
                Check(keys.FilterRaw(packet, panel) == panel, "mixed report initial down", __FILE__, __LINE__);
                packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_1_UP | RI_MOUSE_BUTTON_2_DOWN;
                Check(keys.FilterRaw(packet, !panel) == panel, "mixed report follows release", __FILE__, __LINE__);
                packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_2_UP;
                Check(keys.FilterRaw(packet, !panel) == panel, "mixed report pairs second release", __FILE__, __LINE__);
            }
            for (const auto type : {RIM_TYPEMOUSE, RIM_TYPEKEYBOARD})
            {
                packet = {};
                packet.header.dwType = type;
                if (type == RIM_TYPEMOUSE)
                    packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_1_DOWN;
                else
                    packet.data.keyboard.VKey = 'A';
                packet.header.hDevice = w1;
                Check(!keys.FilterRaw(packet, false), "first device down", __FILE__, __LINE__);
                packet.header.hDevice = w2;
                Check(keys.FilterRaw(packet, true), "second device down", __FILE__, __LINE__);
                if (type == RIM_TYPEMOUSE)
                    packet.data.mouse.usButtonFlags = RI_MOUSE_BUTTON_1_UP;
                else
                    packet.data.keyboard.Flags = RI_KEY_BREAK;
                packet.header.hDevice = w1;
                Check(!keys.FilterRaw(packet, true), "first device release", __FILE__, __LINE__);
                packet.header.hDevice = w2;
                Check(keys.FilterRaw(packet, false), "second device release", __FILE__, __LINE__);
            }
            packet.header.dwType = RIM_TYPEHID;
            Check(!keys.FilterRaw(packet, true), "preserve raw HID", __FILE__, __LINE__);
            bool shortcut{};
            keys.Filter(WM_KEYDOWN, VK_F12, 0, true, &shortcut);
            Check(shortcut, "panel recovery shortcut", __FILE__, __LINE__);
            keys.Filter(WM_KEYDOWN, VK_F12, 1L << 30, true, &shortcut);
            Check(!shortcut, "ignore shortcut repeats", __FILE__, __LINE__);
            Check(IsOverlayInput(WM_KEYDOWN, 0) && IsOverlayInput(WM_KEYUP, 0) &&
                  IsOverlayInput(WM_SYSKEYDOWN, 0) && IsOverlayInput(WM_CHAR, 0) &&
                  IsOverlayInput(WM_LBUTTONUP, 0) && IsOverlayInput(WM_MOUSEMOVE, 0) &&
                  IsOverlayInput(WM_MOUSEWHEEL, 0) && !IsOverlayInput(WM_CAPTURECHANGED, 0) &&
                  !IsOverlayInput(WM_KILLFOCUS, 0) && !IsOverlayInput(WM_CLOSE, 0),
                  "exclusive input covers keyboard and mouse only", __FILE__, __LINE__);
            g_origMessages = 0;
            SendMessageW(w2, WM_KEYDOWN, VK_RETURN, 0);
            SendMessageW(w2, WM_KEYUP, VK_RETURN, 0);
            SendMessageW(w2, WM_LBUTTONDOWN, MK_LBUTTON, 0);
            SendMessageW(w2, WM_LBUTTONUP, 0, 0);
            Check(g_origMessages.load() == 0, "consumed zero-result input never reaches game", __FILE__, __LINE__);
            Check(SendMessageW(w2, WM_APP + 1, 0, 0) == 0x1234, "normal forwarding still works", __FILE__, __LINE__);
            g_handlerCalls = 0;
            Check(SendMessageW(w2, WM_APP + 20, 0, 0) == 0x55, "user-data handler result", __FILE__, __LINE__);
            Check(seenUserData.load() == &marker, "user-data handler gets its pointer", __FILE__, __LINE__);
            Check(g_handlerCalls.load() == 0, "plain handler replaced by user-data handler", __FILE__, __LINE__);

            hook.SetMessageHandler(TestHandler);
            seenUserData = nullptr;
            SendMessageW(w2, WM_APP + 20, 0, 0);
            Check(seenUserData.load() == nullptr, "user-data handler replaced by plain handler", __FILE__, __LINE__);
        }

        // Destroy messages reach the original and clean up
        g_origDestroy = 0;
        g_origNcDestroy = 0;
        DestroyWindow(w2);
        Check(g_origDestroy.load() == 1 && g_origNcDestroy.load() == 1, "destroy messages forwarded", __FILE__, __LINE__);
        Check(hook.HookedCount() == 0, "no active hook after destroy", __FILE__, __LINE__);
        DestroyWindow(w1);

        // Re-hook after UnhookAll
        HWND w3 = MakeTestWindow();
        Check(hook.Hook(w3), "hook before UnhookAll", __FILE__, __LINE__);
        hook.UnhookAll();
        Check(hook.HookedCount() == 0, "UnhookAll leaves no active hook", __FILE__, __LINE__);
        Check(GetWindowLongPtrW(w3, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOrigProc),
              "UnhookAll restores", __FILE__, __LINE__);
        Check(hook.Hook(w3), "re-hook after UnhookAll", __FILE__, __LINE__);
        g_handlerCalls = 0;
        SendMessageW(w3, WM_APP + 1, 0, 0);
        Check(g_handlerCalls.load() == 1, "handler active after re-hook", __FILE__, __LINE__);
        hook.UnhookAll();
        DestroyWindow(w3);

        // Another party subclasses after us: do not clobber it
        HWND w4 = MakeTestWindow();
        Check(hook.Hook(w4), "hook before external subclass", __FILE__, __LINE__);
        g_outerPrevious = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(w4, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TestOuterProc)));
        Check(!hook.Unhook(w4), "unhook refuses to drop outer subclass", __FILE__, __LINE__);
        Check(GetWindowLongPtrW(w4, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOuterProc),
              "outer subclass kept", __FILE__, __LINE__);
        g_handlerCalls = 0;
        Check(SendMessageW(w4, WM_APP + 1, 0, 0) == 0x1234, "pass-through still reaches original", __FILE__, __LINE__);
        Check(g_handlerCalls.load() == 0, "pass-through skips handler", __FILE__, __LINE__);
        g_origDestroy = 0;
        g_origNcDestroy = 0;
        DestroyWindow(w4);
        Check(g_origDestroy.load() == 1 && g_origNcDestroy.load() == 1, "chained destroy forwarded", __FILE__, __LINE__);
        Check(hook.HookedCount() == 0, "no active hook after chained destroy", __FILE__, __LINE__);

        // Unhook while DispatchProc is entered but has not incremented its in-flight count.
        // The original procedure must still be invoked. DefWindowProcW returns 0 for WM_APP.
        {
            std::atomic<HWND> shared{nullptr};
            std::atomic<int> ownerReady{0};
            std::thread owner([&]()
            {
                HWND hw = MakeTestWindow();
                if (!hw)
                {
                    ownerReady.store(-1);
                    return;
                }
                shared.store(hw);
                ownerReady.store(1);
                MSG m;
                while (GetMessageW(&m, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            });
            while (ownerReady.load() == 0)
                SwitchToThread();
            if (ownerReady.load() < 0)
            {
                owner.join();
                Check(false, "preamble owner window created", __FILE__, __LINE__);
            }
            else
            {
                HWND hw = shared.load();
                const bool hooked = hook.Hook(hw);
                Check(hooked, "hook before preamble unhook", __FILE__, __LINE__);
                if (!hooked)
                {
                    SendMessageW(hw, WM_APP + 9, 0, 0);
                    owner.join();
                }
                else
                {
                    hook.SetBeforeDispatch(TestBeforeDispatch);
                    g_beforeDispatchPhase.store(0);
                    g_origMessages = 0;
                    std::atomic<LRESULT> delivered{-1};
                    std::thread sender([&]()
                    {
                        g_beforeDispatchPhase.store(1);
                        delivered.store(SendMessageW(hw, WM_APP + 1, 0, 0));
                    });
                    while (g_beforeDispatchPhase.load() != 2)
                        SwitchToThread();
                    Check(hook.Unhook(hw), "unhook during dispatch preamble", __FILE__, __LINE__);
                    g_beforeDispatchPhase.store(3);
                    sender.join();
                    hook.SetBeforeDispatch(nullptr);
                    Check(delivered.load() == 0x1234, "preamble dispatch still reaches the original", __FILE__, __LINE__);
                    Check(g_origMessages.load() >= 1, "original procedure ran after preamble unhook", __FILE__, __LINE__);
                    SendMessageW(hw, WM_APP + 9, 0, 0);
                    owner.join();
                }
            }
        }

        // Cross-thread: the owner thread pumps while this thread hooks, sends, and unhooks.
        // Readiness is separate from the HWND so a failed CreateWindow cannot spin forever.
        std::atomic<HWND> shared{nullptr};
        std::atomic<int> ownerReady{0};
        std::thread owner([&]()
        {
            HWND hw = MakeTestWindow();
            if (!hw)
            {
                ownerReady.store(-1);
                return;
            }
            shared.store(hw);
            ownerReady.store(1);
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        });
        while (ownerReady.load() == 0)
            SwitchToThread();
        if (ownerReady.load() < 0)
        {
            owner.join();
            Check(false, "owner window created", __FILE__, __LINE__);
        }
        else
        {
        HWND shw = shared.load();

        std::atomic<bool> stop{false};
        std::atomic<int> sent{0};
        std::thread sender([&]()
        {
            while (!stop.load())
            {
                if (SendMessageW(shw, WM_APP + 1, 0, 0) == 0x1234)
                    ++sent;
            }
        });
        int installs = 0;
        int observed = 0;
        for (int i = 0; i < 100; ++i)
        {
            if (!hook.Hook(shw))
            {
                hook.UnhookAll();
                continue;
            }
            ++installs;
            const int before = g_handlerCalls.load();
            const LRESULT delivered = SendMessageW(shw, WM_APP + 1, 0, 0);
            if (delivered == 0x1234 && g_handlerCalls.load() > before)
                ++observed;
            hook.UnhookAll();
        }
        stop.store(true);
        sender.join();
        Check(installs > 0, "at least one cross-thread hook installed", __FILE__, __LINE__);
        Check(observed > 0, "handler saw a message while the hook was installed", __FILE__, __LINE__);
        Check(sent.load() > 0, "messages delivered during hook churn", __FILE__, __LINE__);
        Check(GetWindowLongPtrW(shw, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOrigProc),
              "original restored after churn", __FILE__, __LINE__);
        SendMessageW(shw, WM_APP + 9, 0, 0);
        owner.join();
        Check(hook.HookedCount() == 0, "no active hooks remain", __FILE__, __LINE__);
        }

        // Cross-thread UnhookAll while the host original WNDPROC is blocked waiting for it
        // (reproduces PostQuitMessage/ExitProcess called from inside a host WNDPROC).
        {
            HWND w5 = MakeTestWindow();
            Check(w5 != nullptr, "orig-unhook window created", __FILE__, __LINE__);
            Check(hook.Hook(w5), "hook before orig-triggered UnhookAll", __FILE__, __LINE__);
            g_origUnhookDrained.store(-1);
            Check(SendMessageW(w5, WM_APP + 4, 0, 0) == 0x44,
                  "orig-triggered cross-thread UnhookAll does not deadlock", __FILE__, __LINE__);
            Check(g_origUnhookDrained.load() == 1,
                  "UnhookAll drains without waiting on original WNDPROC", __FILE__, __LINE__);
            Check(GetWindowLongPtrW(w5, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOrigProc),
                  "original restored during orig-triggered UnhookAll", __FILE__, __LINE__);
            Check(hook.HookedCount() == 0, "no active hooks after orig-triggered UnhookAll", __FILE__, __LINE__);
            DestroyWindow(w5);
        }

        // Same-thread UnhookAll from inside MessageHandler skips the drain wait and returns false.
        {
            HWND w6 = MakeTestWindow();
            Check(w6 != nullptr, "reentrant-unhook window created", __FILE__, __LINE__);
            Check(hook.Hook(w6), "hook before handler-triggered UnhookAll", __FILE__, __LINE__);
            g_handlerUnhookDrained.store(-1);
            Check(SendMessageW(w6, WM_APP + 5, 0, 0) == 0x55, "handler-triggered UnhookAll returns", __FILE__, __LINE__);
            Check(g_handlerUnhookDrained.load() == 0,
                  "re-entrant UnhookAll from handler reports not drained", __FILE__, __LINE__);
            Check(GetWindowLongPtrW(w6, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&TestOrigProc),
                  "original restored during handler-triggered UnhookAll", __FILE__, __LINE__);
            DestroyWindow(w6);
        }

        // Bounded drain timeout when another thread is stuck inside MessageHandler.
        {
            g_stalledHandlerEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            g_stalledHandlerRelease = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            std::atomic<HWND> stalledHwnd{nullptr};
            std::atomic<int> stalledReady{0};
            std::thread stalledOwner([&]()
            {
                HWND hw = MakeTestWindow();
                if (!hw)
                {
                    stalledReady.store(-1);
                    return;
                }
                stalledHwnd.store(hw);
                stalledReady.store(1);
                MSG m;
                while (GetMessageW(&m, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            });
            while (stalledReady.load() == 0)
                SwitchToThread();
            if (stalledReady.load() < 0)
            {
                stalledOwner.join();
                Check(false, "stalled-handler owner window created", __FILE__, __LINE__);
            }
            else
            {
                HWND hw = stalledHwnd.load();
                Check(hook.Hook(hw), "hook before stalled-handler UnhookAll", __FILE__, __LINE__);
                std::thread sender([hw]() { SendMessageW(hw, WM_APP + 6, 0, 0); });
                Check(WaitForSingleObject(g_stalledHandlerEntered, 2000) == WAIT_OBJECT_0,
                      "stalled handler entered", __FILE__, __LINE__);
                Check(!hook.UnhookAll(50), "UnhookAll times out cleanly when handler is stalled", __FILE__, __LINE__);
                SetEvent(g_stalledHandlerRelease);
                sender.join();
                Check(hook.UnhookAll(200), "UnhookAll drains once stalled handler returns", __FILE__, __LINE__);
                SendMessageW(hw, WM_APP + 9, 0, 0);
                stalledOwner.join();
            }
            if (g_stalledHandlerEntered)
            {
                CloseHandle(g_stalledHandlerEntered);
                g_stalledHandlerEntered = nullptr;
            }
            if (g_stalledHandlerRelease)
            {
                CloseHandle(g_stalledHandlerRelease);
                g_stalledHandlerRelease = nullptr;
            }
        }

        // Deferred capture-release fallback when SendMessageTimeoutW times out and PostMessageW fails:
        // keeping the hook attached lets the next pumped message release capture on the window-owning
        // thread while forwarding that message to the host WNDPROC.
        {
            static std::atomic<bool> s_inputClosed{false};
            static std::atomic<bool> s_overlayOwnsCapture{false};
            static std::atomic<uint32_t> s_forwardedButtons{0};
            static std::atomic<DWORD> s_releaseThreadId{0};
            static std::atomic<int> s_releaseCalls{0};
            static HANDLE s_blockOwnerEvent = nullptr;
            static HANDLE s_ownerBlockedEvent = nullptr;

            s_inputClosed.store(false);
            s_overlayOwnsCapture.store(true);
            s_forwardedButtons.store(1u);
            s_releaseThreadId.store(0);
            s_releaseCalls.store(0);
            s_blockOwnerEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            s_ownerBlockedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

            std::atomic<HWND> fbHwnd{nullptr};
            std::atomic<DWORD> fbOwnerTid{0};
            std::atomic<int> fbReady{0};
            std::atomic<bool> captureAcquired{false};
            static std::atomic<bool> s_captureClearedAfterFallback{false};
            s_captureClearedAfterFallback.store(false);

            std::thread fbOwner([&]()
            {
                fbOwnerTid.store(GetCurrentThreadId());
                HWND hw = MakeTestWindow();
                if (!hw)
                {
                    fbReady.store(-1);
                    return;
                }
                SetCapture(hw);
                captureAcquired.store(GetCapture() == hw);
                fbHwnd.store(hw);
                fbReady.store(1);

                // Block briefly so cross-thread SendMessageTimeoutW times out.
                SetEvent(s_ownerBlockedEvent);
                WaitForSingleObject(s_blockOwnerEvent, 5000);

                MSG m;
                while (GetMessageW(&m, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            });

            while (fbReady.load() == 0)
                SwitchToThread();
            if (fbReady.load() < 0)
            {
                SetEvent(s_blockOwnerEvent);
                fbOwner.join();
                Check(false, "deferred-release owner window created", __FILE__, __LINE__);
            }
            else
            {
                HWND hw = fbHwnd.load();
                hook.SetMessageHandler([](HWND hWnd, UINT, WPARAM, LPARAM) -> LRESULT
                {
                    if (ShouldFallbackReleaseOnClosedInput(s_inputClosed, s_overlayOwnsCapture, s_forwardedButtons))
                    {
                        s_releaseThreadId.store(GetCurrentThreadId());
                        const bool ownedCapture = s_overlayOwnsCapture.exchange(false);
                        s_forwardedButtons.exchange(0);
                        if (ownedCapture && GetCapture() == hWnd)
                            ReleaseCapture();
                        s_captureClearedAfterFallback.store(GetCapture() == nullptr);
                        ++s_releaseCalls;
                        return 0;
                    }
                    return 0;
                });
                Check(hook.Hook(hw), "hook installed for deferred-release fallback", __FILE__, __LINE__);
                Check(WaitForSingleObject(s_ownerBlockedEvent, 2000) == WAIT_OBJECT_0,
                      "owner thread entered blocked state", __FILE__, __LINE__);

                // Simulate UnhookWindowProc: close input, attempt SendMessageTimeoutW (times out),
                // simulate PostMessageW failure (no release message queued), keep state and hook intact.
                s_inputClosed.store(true);
                DWORD_PTR sendResult = 0;
                const LRESULT sent = SendMessageTimeoutW(
                    hw, WM_APP + 50, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 30, &sendResult);
                Check(sent == 0, "SendMessageTimeoutW times out while window thread is blocked", __FILE__, __LINE__);
                Check(ShouldFallbackReleaseOnClosedInput(s_inputClosed, s_overlayOwnsCapture, s_forwardedButtons),
                      "release obligation retained after timeout and failed PostMessageW", __FILE__, __LINE__);

                // Unblock window thread and send a normal host message without any queued release message.
                SetEvent(s_blockOwnerEvent);
                Check(SendMessageW(hw, WM_APP + 1, 0, 0) == 0x1234,
                      "host WNDPROC still receives the next message after fallback release", __FILE__, __LINE__);
                Check(s_releaseCalls.load() == 1,
                      "fallback release ran once on next pumped message", __FILE__, __LINE__);
                Check(s_releaseThreadId.load() == fbOwnerTid.load(),
                      "fallback release ran on window-owning thread", __FILE__, __LINE__);
                Check(!s_overlayOwnsCapture.load() && s_forwardedButtons.load() == 0,
                      "fallback release cleared capture and button state", __FILE__, __LINE__);
                if (captureAcquired.load())
                    Check(s_captureClearedAfterFallback.load(),
                          "fallback release cleared Win32 capture on owner thread", __FILE__, __LINE__);

                Check(hook.UnhookAll(500), "UnhookAll succeeds after fallback release", __FILE__, __LINE__);
                SendMessageW(hw, WM_APP + 9, 0, 0);
                fbOwner.join();
            }

            if (s_blockOwnerEvent)
            {
                CloseHandle(s_blockOwnerEvent);
                s_blockOwnerEvent = nullptr;
            }
            if (s_ownerBlockedEvent)
            {
                CloseHandle(s_ownerBlockedEvent);
                s_ownerBlockedEvent = nullptr;
            }
        }

        hook.SetMessageHandler(nullptr);
        hook.SetErrorLogger(nullptr);
        hook.SetBeforeDispatch(nullptr);
    }

    void TestOverlayReleaseClaim()
    {
        std::atomic<uint32_t> current{1};
        std::atomic<uint32_t> applied{0};

        Check(ClaimOverlayRelease(current, applied, 1, false), "first release claims the hide", __FILE__, __LINE__);
        // Reopening does not change the generation. A delayed duplicate must not claim again.
        Check(!ClaimOverlayRelease(current, applied, 1, false), "duplicate release after reopen is ignored", __FILE__, __LINE__);

        current.store(2);
        Check(!ClaimOverlayRelease(current, applied, 1, false), "stale hide is ignored", __FILE__, __LINE__);
        Check(ClaimOverlayRelease(current, applied, 2, false), "newer hide claims", __FILE__, __LINE__);
        Check(!ClaimOverlayRelease(current, applied, 2, false), "newer hide is also idempotent", __FILE__, __LINE__);

        Check(ClaimOverlayRelease(current, applied, 0, true), "unhook force still runs", __FILE__, __LINE__);
        Check(!ClaimOverlayRelease(current, applied, 2, false), "force consumes the current generation", __FILE__, __LINE__);

        std::mutex gate;
        std::atomic<bool> pending{true};
        {
            std::lock_guard<std::mutex> lock(gate);
            current.store(3);
            pending.store(true);
        }
        {
            std::lock_guard<std::mutex> lock(gate);
            Check(!ClearPendingIfCurrent(current, pending, 2), "older post does not clear a newer hide", __FILE__, __LINE__);
        }
        Check(pending.load(), "newer hide stays pending", __FILE__, __LINE__);
        {
            std::lock_guard<std::mutex> lock(gate);
            Check(ClearPendingIfCurrent(current, pending, 3), "matching post clears pending", __FILE__, __LINE__);
        }
        Check(!pending.load(), "matching generation consumed the request", __FILE__, __LINE__);
    }

    void TestShutdownGuard()
    {
        HookActivityTracker::shutdown();
        {
            HookActivityTracker::Guard guard;
            Check(!guard.invoke, "shutdown suppresses guard.invoke", __FILE__, __LINE__);
        }

        HookActivityTracker::reset();
        HookActivityTracker::Guard rearmed;
        Check(rearmed.invoke, "reset re-enables guard.invoke", __FILE__, __LINE__);
    }

    void TestResettableOnce()
    {
        ResettableOnce once;
        int calls = 0;
        once.call([&]() { ++calls; });
        once.call([&]() { ++calls; });
        Check(calls == 1, "announcement runs once", __FILE__, __LINE__);
        once.reset();
        once.call([&]() { ++calls; });
        Check(calls == 2, "reset re-arms the announcement", __FILE__, __LINE__);

        ResettableOnce shared;
        std::atomic<int> concurrent{0};
        std::atomic<bool> go{false};
        std::thread threads[8];
        for (auto& t : threads)
        {
            t = std::thread([&]()
            {
                while (!go.load())
                    SwitchToThread();
                shared.call([&]() { ++concurrent; Sleep(20); });
            });
        }
        go.store(true);
        for (auto& t : threads)
            t.join();
        Check(concurrent.load() == 1, "concurrent callers announce exactly once", __FILE__, __LINE__);
    }

    void TestHookReapply()
    {
        const int original = StdTarget(4);
        Hook<CallConvention::stdcall_t, int, int> hook;
        g_stdHook = &hook;
        for (int cycle = 0; cycle < 2; ++cycle)
        {
            hook.apply(reinterpret_cast<size_t>(&StdTarget), &StdDetour);
            Check(StdTarget(4) == original + 10, "detour active on each cycle", __FILE__, __LINE__);
            Check(hook.remove_nothrow(), "remove_nothrow on each cycle", __FILE__, __LINE__);
            Check(StdTarget(4) == original, "target restored on each cycle", __FILE__, __LINE__);
        }

        // A failed apply() must abort its Detours transaction so subsequent apply() calls succeed.
        Hook<CallConvention::stdcall_t, int, int> failedHook;
        bool threw = false;
        try
        {
            failedHook.apply(static_cast<size_t>(0), &StdDetour);
        }
        catch (const HydraHook::Core::Exceptions::DetourException&)
        {
            threw = true;
        }
        Check(threw, "apply(0) throws DetourException", __FILE__, __LINE__);
        Check(!failedHook.is_applied(), "failed apply leaves hook unapplied", __FILE__, __LINE__);

        hook.apply(reinterpret_cast<size_t>(&StdTarget), &StdDetour);
        Check(StdTarget(4) == original + 10, "apply succeeds after a failed apply aborted its transaction", __FILE__, __LINE__);
        Check(hook.remove_nothrow(), "remove_nothrow after recovery apply", __FILE__, __LINE__);
        g_stdHook = nullptr;
    }

    void TestUnhookRehookHandles()
    {
        Check(HydraHookEngineUnhook(nullptr) == HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "unhook rejects null engine", __FILE__, __LINE__);
        Check(HydraHookEngineRehook(nullptr) == HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE,
              "rehook rejects null engine", __FILE__, __LINE__);
        Check(HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE != HYDRAHOOK_ERROR_NONE
              && HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE != HYDRAHOOK_ERROR_NO_LOADER_LOCK,
              "unhook incomplete has a distinct error code", __FILE__, __LINE__);

        PHYDRAHOOK_ENGINE engine = MakeBareEngine();
        Check(engine != nullptr, "unhook engine allocated", __FILE__, __LINE__);
        if (!engine)
            return;

        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE,
              "unhook without a worker is a no-op", __FILE__, __LINE__);

        HYDRAHOOK_D3D11_EVENT_CALLBACKS d3d11;
        HYDRAHOOK_D3D11_EVENT_CALLBACKS_INIT(&d3d11);
        d3d11.EvtHydraHookD3D11PrePresent = reinterpret_cast<PFN_HYDRAHOOK_D3D11_PRE_PRESENT>(
            static_cast<uintptr_t>(0x10));
        HydraHookEngineSetD3D11EventCallbacks(engine, &d3d11);
        Check(engine->SavedEventsD3D11.EvtHydraHookD3D11PrePresent == d3d11.EvtHydraHookD3D11PrePresent,
              "registered callbacks are saved for rehook", __FILE__, __LINE__);

        delete engine;
    }

    HANDLE g_rehookHoldReached = nullptr;
    HANDLE g_rehookHoldRelease = nullptr;

    void RehookHoldForOverlapTest(PHYDRAHOOK_ENGINE)
    {
        if (g_rehookHoldReached)
            SetEvent(g_rehookHoldReached);
        if (g_rehookHoldRelease)
            WaitForSingleObject(g_rehookHoldRelease, 10000);
    }

    bool ReadEngineIpc(HMODULE host, HydraHookIpcStatus* out)
    {
        wchar_t stateName[96] = {};
        wchar_t rehookName[96] = {};
        HydraHookIpcFormatNames(GetCurrentProcessId(), reinterpret_cast<uintptr_t>(host), stateName, 96, rehookName, 96);
        const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, stateName);
        if (!mapping)
            return false;
        void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(HydraHookIpcStatus));
        if (!view)
        {
            CloseHandle(mapping);
            return false;
        }
        std::memcpy(out, view, sizeof(*out));
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        return out->Magic == HydraHookIpcMagic && out->Version == HydraHookIpcVersion && out->Size == sizeof(HydraHookIpcStatus);
    }

    bool WaitForEngineIpc(HMODULE host, std::uint32_t state, HydraHookIpcStatus* out, DWORD timeoutMs)
    {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        do
        {
            if (ReadEngineIpc(host, out) && out->State == state)
                return true;
            Sleep(10);
        } while (GetTickCount64() < deadline);
        return false;
    }

    void TestThreadQuitOptOut()
    {
        struct FutureConfig
        {
            HYDRAHOOK_ENGINE_CONFIG Base;
            ULONG_PTR Extra;
        } future{};
        auto& config = future.Base;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        config.Size = sizeof(future);
        config.Logging.IsEnabled = FALSE;
        config.Shutdown.DisableThreadQuitMonitoring = TRUE;
        const HMODULE self = GetModuleHandleW(nullptr);
        PHYDRAHOOK_ENGINE engine = nullptr;
        Check(HydraHookEngineCreate(self, &config, &engine) == HYDRAHOOK_ERROR_NONE,
              "engine accepts a newer config with thread quit monitoring disabled", __FILE__, __LINE__);
        if (!engine)
            return;
        Check(engine->EngineConfig.Size == sizeof(HYDRAHOOK_ENGINE_CONFIG),
              "engine keeps only the config bytes it understands", __FILE__, __LINE__);

        HydraHookIpcStatus status{};
        Check(WaitForEngineIpc(self, HydraHookIpcStateRunning, &status, 5000),
              "opted-out engine publishes Running", __FILE__, __LINE__);
        PostQuitMessage(0);
        MSG message{};
        Check(PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE) != FALSE && message.message == WM_QUIT,
              "thread quit message is still delivered", __FILE__, __LINE__);
        Check(!engine->ShutdownCleanupDone.load(), "thread quit does not stop the opted-out engine", __FILE__, __LINE__);
        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE, "opted-out engine unhooks", __FILE__, __LINE__);
        Check(HydraHookEngineDestroy(self) == HYDRAHOOK_ERROR_NONE, "opted-out engine destroys", __FILE__, __LINE__);
    }

    void TestEngineIpcLifecycle()
    {
        HYDRAHOOK_ENGINE_CONFIG config;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        config.Logging.IsEnabled = FALSE;
        const HMODULE self = GetModuleHandleW(nullptr);
        PHYDRAHOOK_ENGINE engine = nullptr;
        Check(HydraHookEngineCreate(self, &config, &engine) == HYDRAHOOK_ERROR_NONE,
              "ipc engine created", __FILE__, __LINE__);
        if (!engine)
            return;

        HydraHookIpcStatus status{};
        Check(ReadEngineIpc(self, &status), "status block is published", __FILE__, __LINE__);
        Check(status.Generation == 1, "initial generation is 1", __FILE__, __LINE__);
        Check(status.State == HydraHookIpcStateInitializing || status.State == HydraHookIpcStateRunning,
              "create publishes Initializing or Running", __FILE__, __LINE__);
        Check(WaitForEngineIpc(self, HydraHookIpcStateRunning, &status, 5000),
              "worker publishes Running", __FILE__, __LINE__);

        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE, "ipc unhook", __FILE__, __LINE__);
        Check(WaitForEngineIpc(self, HydraHookIpcStateStopped, &status, 5000),
              "manual unhook publishes Stopped", __FILE__, __LINE__);
        Check(status.ShutdownOrigin == HydraHookIpcShutdownOriginManualUnhook,
              "stopped origin is ManualUnhook", __FILE__, __LINE__);
        Check((status.Flags & HydraHookIpcFlagRehookSupported) != 0,
              "manual unhook can be rehooked", __FILE__, __LINE__);
        Check(status.Generation == 1, "unhook keeps the generation", __FILE__, __LINE__);

        wchar_t stateName[96] = {};
        wchar_t rehookName[96] = {};
        HydraHookIpcFormatNames(GetCurrentProcessId(), reinterpret_cast<uintptr_t>(self), stateName, 96, rehookName, 96);
        const HANDLE rehook = OpenEventW(EVENT_MODIFY_STATE, FALSE, rehookName);
        Check(rehook != nullptr, "rehook event is openable", __FILE__, __LINE__);
        if (rehook)
        {
            Check(SetEvent(rehook) != FALSE, "rehook event signals", __FILE__, __LINE__);
            CloseHandle(rehook);
        }

        const ULONGLONG deadline = GetTickCount64() + 5000;
        bool restarted = false;
        do
        {
            if (ReadEngineIpc(self, &status) && status.Generation == 2
                && (status.State == HydraHookIpcStateRunning || status.State == HydraHookIpcStateHooked))
            {
                restarted = true;
                break;
            }
            Sleep(10);
        } while (GetTickCount64() < deadline);
        Check(restarted, "signaling rehook publishes generation 2 and Running", __FILE__, __LINE__);

        const ULONGLONG phaseDeadline = GetTickCount64() + 5000;
        bool callbackLeft = false;
        do
        {
            const std::int32_t phase = engine->RehookWaitPhase.load();
            if (phase != HydraHookIpcPhaseInCallback && phase != HydraHookIpcPhaseInCallbackExternal)
            {
                callbackLeft = true;
                break;
            }
            Sleep(10);
        } while (GetTickCount64() < phaseDeadline);
        Check(callbackLeft, "creating callback released the phase before the overlap hold", __FILE__, __LINE__);

        HANDLE holdReached = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE holdRelease = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_rehookHoldReached = holdReached;
        g_rehookHoldRelease = holdRelease;
        HydraHookIpcRehookHoldForTest.store(RehookHoldForOverlapTest, std::memory_order_release);
        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE,
              "unhook before overlap rehook", __FILE__, __LINE__);
        Check(WaitForEngineIpc(self, HydraHookIpcStateStopped, &status, 5000),
              "overlap setup publishes Stopped", __FILE__, __LINE__);
        const HANDLE overlap = OpenEventW(EVENT_MODIFY_STATE, FALSE, rehookName);
        Check(overlap != nullptr, "overlap rehook event is openable", __FILE__, __LINE__);
        if (overlap)
        {
            Check(SetEvent(overlap) != FALSE, "overlap rehook event signals", __FILE__, __LINE__);
            CloseHandle(overlap);
        }
        const bool held = holdReached && WaitForSingleObject(holdReached, 5000) == WAIT_OBJECT_0;
        Check(held, "rehook callback holds before releasing the phase", __FILE__, __LINE__);
        if (held)
        {
            Check(engine->RehookWaitPhase.load() == HydraHookIpcPhaseInCallback,
                  "creating callback still owns the phase", __FILE__, __LINE__);
            Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE,
                  "replacement worker stops while the callback owns the phase", __FILE__, __LINE__);
            Check(engine->RehookWaitPhase.load() == HydraHookIpcPhaseInCallbackExternal,
                  "worker publishes the external wait before the callback leaves", __FILE__, __LINE__);
        }
        if (holdRelease)
            SetEvent(holdRelease);
        HydraHookIpcRehookHoldForTest.store(nullptr, std::memory_order_release);
        const ULONGLONG armedDeadline = GetTickCount64() + 5000;
        bool armed = false;
        do
        {
            if (engine->RehookWaitPhase.load() == HydraHookIpcPhaseArmed)
            {
                armed = true;
                break;
            }
            Sleep(10);
        } while (GetTickCount64() < armedDeadline);
        Check(armed, "callback leaves the worker registration armed", __FILE__, __LINE__);
        const HANDLE again = OpenEventW(EVENT_MODIFY_STATE, FALSE, rehookName);
        Check(again != nullptr, "armed rehook event is openable", __FILE__, __LINE__);
        if (again)
        {
            Check(SetEvent(again) != FALSE, "armed rehook event signals", __FILE__, __LINE__);
            CloseHandle(again);
        }
        const ULONGLONG thirdDeadline = GetTickCount64() + 5000;
        bool third = false;
        do
        {
            if (ReadEngineIpc(self, &status) && status.Generation == 4
                && (status.State == HydraHookIpcStateRunning || status.State == HydraHookIpcStateHooked))
            {
                third = true;
                break;
            }
            Sleep(10);
        } while (GetTickCount64() < thirdDeadline);
        Check(third, "the preserved registration restarts the engine", __FILE__, __LINE__);
        if (holdReached)
            CloseHandle(holdReached);
        if (holdRelease)
            CloseHandle(holdRelease);
        g_rehookHoldReached = nullptr;
        g_rehookHoldRelease = nullptr;

        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE, "unhook after rehook", __FILE__, __LINE__);
        const HYDRAHOOK_ERROR destroyed = HydraHookEngineDestroy(self);
        Check(destroyed == HYDRAHOOK_ERROR_NONE, "destroy removes the engine", __FILE__, __LINE__);
        HookActivityTracker::reset();
        Check(!ReadEngineIpc(self, &status), "status block is removed on destroy", __FILE__, __LINE__);
        const HANDLE stale = OpenEventW(EVENT_MODIFY_STATE, FALSE, rehookName);
        Check(stale == nullptr, "rehook event is removed on destroy", __FILE__, __LINE__);
        if (stale)
            CloseHandle(stale);
    }
}

static void TestDxgiCatalog()
{
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = sizeof(dos);
    IMAGE_NT_HEADERS64 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt.FileHeader.Characteristics = IMAGE_FILE_DLL;
    nt.FileHeader.NumberOfSections = 1;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(nt.OptionalHeader);
    nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt.OptionalHeader.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    nt.OptionalHeader.SizeOfHeaders = 512;
    IMAGE_SECTION_HEADER section{};
    std::memcpy(section.Name, ".hhcat", 6);
    section.Misc.VirtualSize = 32;
    section.SizeOfRawData = 32;
    section.PointerToRawData = 512;
    section.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
    std::array<std::uint8_t, 584> file{};
    const auto writeHeaders = [&]
    {
        std::memcpy(file.data(), &dos, sizeof(dos));
        std::memcpy(file.data() + sizeof(dos), &nt, sizeof(nt));
        std::memcpy(file.data() + sizeof(dos) + sizeof(nt), &section, sizeof(section));
    };
    writeHeaders();
    std::memcpy(file.data() + 512, "HHQ1RSDS", 8);
    file[512 + 24] = 1; // Age
    file[512 + 28] = 0x70;
    file[512 + 29] = 0x6c;
    const auto entry = hydrahook::dxgi::ParseCatalog(file);
    Check(entry && entry->GetterRva == 0x6c70 && entry->CodeView[20] == 1,
        "read the catalog payload", __FILE__, __LINE__);
    Check(!hydrahook::dxgi::ParseCatalog(std::span(file).first(543)),
        "reject truncated section data", __FILE__, __LINE__);
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY].VirtualAddress = 520;
    writeHeaders();
    Check(!hydrahook::dxgi::ParseCatalog(file), "reject payload overlapping the certificate table", __FILE__, __LINE__);
    nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY].VirtualAddress = 0;
    section.Characteristics |= IMAGE_SCN_MEM_EXECUTE;
    writeHeaders();
    Check(!hydrahook::dxgi::ParseCatalog(file), "reject executable catalog sections", __FILE__, __LINE__);

    using namespace CoreAudioHooking;
    Check(!ParseAudioCatalog(file), "reject DXGI record", __FILE__, __LINE__);
    section.Misc.VirtualSize = section.SizeOfRawData = 72;
    writeHeaders();
    auto build = VerifiedAudioSes[0];
    const auto parse = [&]
    {
        std::memcpy(file.data() + 516, &build, sizeof(build));
        return ParseAudioCatalog(file);
    };
    std::memcpy(file.data() + 512, "HHA1", 4);
    Check(!parse(), "reject executable AudioSes sections", __FILE__, __LINE__);
    section.Characteristics &= ~IMAGE_SCN_MEM_EXECUTE;
    writeHeaders();
    const auto audio = parse();
    Check(audio && !std::memcmp(&*audio, &build, sizeof(build)) && !hydrahook::dxgi::ParseCatalog(file),
        "round trip the isolated AudioSes payload", __FILE__, __LINE__);
    Check(!ParseAudioCatalog(std::span(file).first(583)), "reject truncated audio record", __FILE__, __LINE__);
    file[515] = '2';
    Check(!parse(), "reject unknown audio schema", __FILE__, __LINE__);
    file[515] = '1';
    build.renderTable = build.imageSize - 8;
    Check(!parse(), "reject incomplete render table", __FILE__, __LINE__);
    build = VerifiedAudioSes[0];
    build.layout.format = build.layout.parent;
    Check(!parse(), "reject overlapping fields", __FILE__, __LINE__);
    build = VerifiedAudioSes[0];
    build.codeView[0] = 0;
    Check(!parse(), "require RSDS", __FILE__, __LINE__);
}

static void TestDxgiCatalogReadQueue()
{
    using namespace hydrahook::dxgi;
    CatalogReadQueue queue;
    const auto abandoned = queue.Request(true);
    Check(abandoned.has_value(), "first catalog request permits a launch", __FILE__, __LINE__);
    queue.Request(false);
    const auto restart = queue.Request(true);
    Check(restart && restart != abandoned, "rehook can launch after an interrupted startup", __FILE__, __LINE__);
    if (abandoned)
        queue.StartFailed(*abandoned);
    const auto first = queue.Claim();
    Check(first && first == restart && !queue.Claim(), "only a running thread claims the latest request", __FILE__, __LINE__);
    queue.Request(false);
    Check(!queue.Request(true) && queue.Pending(), "rehook leaves a fresh request on the existing worker", __FILE__, __LINE__);
    const auto second = first ? queue.Finish(*first, CatalogEntry{{}, 1}) : std::nullopt;
    Check(second && !queue.Entry(),
        "result from before rehook is discarded and a reread is requested", __FILE__, __LINE__);
    Check(second && second != first, "worker reads the new generation", __FILE__, __LINE__);
    Check(second && !queue.Finish(*second, CatalogEntry{{}, 2}) &&
        queue.Entry() && queue.Entry()->GetterRva == 2 && !queue.Pending(),
        "only the fresh read becomes available after rehook", __FILE__, __LINE__);

    Check(queue.Request(true).has_value(), "a completed worker permits a new request", __FILE__, __LINE__);
    const auto third = queue.Claim();
    queue.Request(false);
    Check(third && !queue.Finish(*third, CatalogEntry{{}, 3}) && !queue.Entry() && !queue.Pending(),
        "shutdown discards the read and ends the worker without retrying", __FILE__, __LINE__);
}

static void TestD3D12ResizeQueues(const hydrahook::dxgi::CatalogEntry* candidate = nullptr)
{
    D3D12ResizePreExtension pre{};
    HYDRAHOOK_EVT_PRE_EXTENSION_INIT(&pre, nullptr, nullptr);
    Check(!pre.Deferred, "D3D12 resize proceeds by default", __FILE__, __LINE__);
    Check(!HydraHookEngineDeferD3D12Resize(&pre) && !pre.Deferred,
        "defer rejects an inactive extension", __FILE__, __LINE__);
    {
        D3D12ResizeCallbackScope callback(pre);
        HYDRAHOOK_EVT_PRE_EXTENSION other{};
        Check(!HydraHookEngineDeferD3D12Resize(&other) && !pre.Deferred,
            "defer rejects extensions from other callbacks", __FILE__, __LINE__);
        Check(HydraHookEngineDeferD3D12Resize(&pre) && pre.Deferred,
            "public API defers the active D3D12 resize", __FILE__, __LINE__);
    }
    Check(!HydraHookEngineDeferD3D12Resize(&pre), "defer rejects expired callbacks", __FILE__, __LINE__);
    Check(!GetUniformD3D12PresentQueue(0, nullptr), "missing queue list has no exact association", __FILE__, __LINE__);

    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    const bool created = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    Check(created, "WARP device for D3D12 resize queues", __FILE__, __LINE__);
    if (!created)
        return;
    D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<ID3D12CommandQueue> first, second;
    const bool queues = SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&first))) &&
        SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&second)));
    Check(queues, "two direct queues for D3D12 resize", __FILE__, __LINE__);
    if (!queues)
        return;

    IUnknown* uniform[]{first.Get(), first.Get()};
    ComPtr<ID3D12CommandQueue> resolved;
    resolved.Attach(GetUniformD3D12PresentQueue(2, uniform));
    Check(resolved.Get() == first.Get(), "uniform resize queues provide an exact association", __FILE__, __LINE__);
    IUnknown* mixed[]{first.Get(), second.Get()};
    Check(!GetUniformD3D12PresentQueue(2, mixed), "mixed resize queues have no single owner", __FILE__, __LINE__);
    mixed[1] = nullptr;
    Check(!GetUniformD3D12PresentQueue(2, mixed), "missing buffer queue prevents an exact association", __FILE__, __LINE__);

    // No engine is active, so only the private getter can resolve this chain.
    const HWND window = CreateWindowExW(0, L"STATIC", L"HydraHook queue lookup", WS_OVERLAPPEDWINDOW,
        0, 0, 128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(window != nullptr, "window for late D3D12 queue lookup", __FILE__, __LINE__);
    if (!window)
        return;
    DXGI_SWAP_CHAIN_DESC1 swapDesc{};
    swapDesc.Width = 64;
    swapDesc.Height = 64;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;
    const auto hr = factory->CreateSwapChainForHwnd(first.Get(), window, &swapDesc, nullptr, nullptr, &chain);
    Check(SUCCEEDED(hr), "swap chain for late D3D12 queue lookup", __FILE__, __LINE__);
    if (SUCCEEDED(hr))
    {
        // Identify the VM binary independently of the CodeView check used by core.
        bool expectedPrivateGetter = false;
#if defined(_M_X64) && !defined(_M_ARM64EC)
        const auto* image = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"dxgi.dll"));
        if (image)
        {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
            const auto timestamp = nt->FileHeader.TimeDateStamp;
            expectedPrivateGetter = timestamp == 0xa95b76fb || timestamp == 0x8bbaf764;
            std::printf("DXGI PE timestamp 0x%08lx, verified getter expected: %s\n",
                static_cast<unsigned long>(timestamp), expectedPrivateGetter ? "yes" : "no");
        }
#endif
        const std::uint8_t* candidateGetter = nullptr;
        if (candidate)
        {
            candidateGetter = hydrahook::dxgi::FindGetter(
                reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(L"dxgi.dll")), std::span(candidate, 1));
            Check(candidateGetter != nullptr, "candidate CodeView identity matches the loaded DXGI", __FILE__, __LINE__);
            expectedPrivateGetter = true;
        }

        const auto verifiedLookup = [&]
        {
            return candidate ? hydrahook::dxgi::QueryPresentQueue(chain.Get(), candidateGetter)
                : HydraHookEngineGetVerifiedD3D12CommandQueue(chain.Get());
        };
        resolved.Attach(verifiedLookup());
        Check(resolved.Get() == (expectedPrivateGetter ? first.Get() : nullptr),
            "strict late lookup only resolves the supported DXGI binary", __FILE__, __LINE__);
        if (!candidate)
        {
            resolved.Attach(HydraHookEngineGetD3D12CommandQueue(chain.Get()));
            Check(resolved.Get() == (expectedPrivateGetter ? first.Get() : nullptr),
                "public late lookup agrees when there is no captured device queue", __FILE__, __LINE__);
        }

        if (expectedPrivateGetter)
        {
            ComPtr<IDXGISwapChain3> chain3;
            const UINT nodes[]{1, 1};
            IUnknown* secondQueues[]{second.Get(), second.Get()};
            const bool resized = SUCCEEDED(chain.As(&chain3)) && SUCCEEDED(chain3->ResizeBuffers1(
                2, 72, 72, DXGI_FORMAT_UNKNOWN, 0, nodes, secondQueues));
            Check(resized, "reassign both buffers to the second queue", __FILE__, __LINE__);
            if (resized)
            {
                resolved.Attach(verifiedLookup());
                Check(resolved.Get() == second.Get(), "late lookup reflects queue reassignment", __FILE__, __LINE__);
                IUnknown* mixedQueues[]{first.Get(), second.Get()};
                const auto mixedHr = chain3->ResizeBuffers1(2, 80, 80, DXGI_FORMAT_UNKNOWN, 0, nodes, mixedQueues);
                Check(SUCCEEDED(mixedHr), "assign distinct queues to the back buffers", __FILE__, __LINE__);
                if (SUCCEEDED(mixedHr))
                {
                    bool visited[2]{};
                    for (int step = 0; step < 2; ++step)
                    {
                        const auto index = chain3->GetCurrentBackBufferIndex();
                        if (index >= std::size(mixedQueues))
                        {
                            Check(false, "mixed back-buffer index is valid", __FILE__, __LINE__);
                            break;
                        }
                        visited[index] = true;
                        resolved.Attach(verifiedLookup());
                        Check(resolved.Get() == mixedQueues[index], "verified lookup matches the current buffer queue",
                            __FILE__, __LINE__);
                        if (step == 0)
                            Check(chain3->Present(0, 0) == S_OK, "Present advances the mixed-queue swap chain",
                                __FILE__, __LINE__);
                    }
                    Check(visited[0] && visited[1], "lookup exercised every mixed-queue back buffer", __FILE__, __LINE__);
                }
                if (g_failures == 0)
                    std::puts("Verified late lookup returned both presentation queues in order and matched both mixed buffers");
            }
        }
    }
    chain.Reset();
    DestroyWindow(window);
}

    void TestSrwLock()
    {
        SRWLOCK lock = SRWLOCK_INIT;
        {
            SrwExclusiveLock exclusive(&lock);
            exclusive.unlock();
            exclusive.unlock();
            SrwSharedLock shared(&lock);
            shared.unlock();
            shared.unlock();
        }

        {
            SrwSharedLock shared(&lock);
            SrwTryExclusiveLock exclusive(&lock);
            Check(!exclusive, "exclusive try fails while shared is held", __FILE__, __LINE__);
            Check(!exclusive.owns_lock(), "failed exclusive try does not own the lock", __FILE__, __LINE__);
        }

        {
            SrwExclusiveLock exclusive(&lock);
            SrwTrySharedLock shared(&lock);
            Check(!shared, "shared try fails while exclusive is held", __FILE__, __LINE__);
        }

        {
            SrwTryExclusiveLock exclusive(&lock);
            Check(static_cast<bool>(exclusive) && exclusive.owns_lock(), "exclusive try succeeds when idle", __FILE__, __LINE__);
            exclusive.unlock();
            SrwTrySharedLock shared(&lock);
            Check(static_cast<bool>(shared), "shared try succeeds when idle", __FILE__, __LINE__);
        }

        std::atomic<int> inside{0};
        std::atomic<int> maxInside{0};
        std::atomic<int> started{0};
        auto reader = [&]()
        {
            SrwSharedLock shared(&lock);
            const int now = inside.fetch_add(1) + 1;
            int prev = maxInside.load();
            while (prev < now && !maxInside.compare_exchange_weak(prev, now))
            {
            }
            started.fetch_add(1);
            while (started.load() < 2)
                SwitchToThread();
            Sleep(10);
            inside.fetch_sub(1);
        };
        std::thread a(reader);
        std::thread b(reader);
        a.join();
        b.join();
        Check(maxInside.load() >= 2, "shared locks allow concurrent readers", __FILE__, __LINE__);
    }

    void TestAsyncLoggingCycle()
    {
        HYDRAHOOK_ENGINE_CONFIG config;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        config.Logging.IsEnabled = TRUE;
        const HMODULE self = GetModuleHandleA(nullptr);
        PHYDRAHOOK_ENGINE engine = nullptr;
        Check(HydraHookEngineCreate(self, &config, &engine) == HYDRAHOOK_ERROR_NONE,
              "create with logging enabled", __FILE__, __LINE__);
        if (!engine)
            return;

        HydraHookIpcStatus status{};
        Check(WaitForEngineIpc(self, HydraHookIpcStateRunning, &status, 5000),
              "async logging worker reaches Running", __FILE__, __LINE__);
        HydraHookEngineLogInfo("async-logging-cycle %d", 1);
        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE, "unhook enabled logger", __FILE__, __LINE__);
        Check(HydraHookEngineRehook(engine) == HYDRAHOOK_ERROR_NONE, "rehook enabled logger", __FILE__, __LINE__);
        Check(WaitForEngineIpc(self, HydraHookIpcStateRunning, &status, 5000),
              "rehook worker reaches Running", __FILE__, __LINE__);
        HydraHookEngineLogWarning("async-logging-rehook %d", 2);
        Check(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE, "unhook after rehook", __FILE__, __LINE__);
        Check(HydraHookEngineDestroy(self) == HYDRAHOOK_ERROR_NONE, "destroy enabled logger", __FILE__, __LINE__);
        HookActivityTracker::reset();

        const std::string logPath = HydraHook::Core::Util::get_process_directory() + "HydraHook.log";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        Check(GetFileAttributesExA(logPath.c_str(), GetFileExInfoStandard, &info) != FALSE,
              "enabled logging creates a log file", __FILE__, __LINE__);
        Check(info.nFileSizeLow > 0 || info.nFileSizeHigh > 0, "async logger flushed file contents", __FILE__, __LINE__);
    }

    void TestOverlayDrawStatsDeferredLog()
    {
        hydrahook::samples::OverlayDrawStats stats("unit");
        for (unsigned i = 0; i < 255; ++i)
            stats.Record(hydrahook::samples::OverlayDrawResult::Submitted);
        stats.MaybeLog();
        stats.Record(hydrahook::samples::OverlayDrawResult::GpuBusy);
        stats.MaybeLog();
        stats.MaybeLog();
    }

    void TestRgbReadbackLutAndFormats()
    {
        for (std::size_t i = 0; i < hydrahook::samples::detail::kBinary16Count; ++i)
        {
            const auto raw = static_cast<std::uint16_t>(i);
            Check(hydrahook::samples::detail::LinearHalfToSrgb(raw)
                      == hydrahook::samples::detail::LinearHalfToSrgbReference(raw),
                  "fp16 sRGB LUT matches the reference formula", __FILE__, __LINE__);
            if (g_failures != 0)
                return;
        }

        auto checkRgb = [](DXGI_FORMAT format, UINT pixelBytes, const std::uint8_t* source, UINT width, UINT height,
                           const std::uint8_t* expected)
        {
            HYDRAHOOK_D3D12_READBACK_FRAME frame{};
            frame.Width = width;
            frame.Height = height;
            frame.RowPitch = width * pixelBytes;
            frame.Format = format;
            std::vector<std::uint8_t> pixels(static_cast<std::size_t>(frame.RowPitch) * height);
            std::memcpy(pixels.data(), source, pixels.size());
            frame.Pixels = pixels.data();
            std::vector<std::uint8_t> rgb;
            hydrahook::samples::ToRgb8(frame, rgb);
            frame.Pixels = nullptr;
            Check(rgb.size() == static_cast<std::size_t>(width) * height * 3, "ToRgb8 reuses the destination size",
                  __FILE__, __LINE__);
            Check(std::memcmp(rgb.data(), expected, rgb.size()) == 0, "CopyRgb8 format coverage", __FILE__, __LINE__);
        };

        const std::uint8_t rgba[]{10, 20, 30, 40, 50, 60, 70, 80};
        const std::uint8_t rgbaExpected[]{10, 20, 30, 50, 60, 70};
        checkRgb(DXGI_FORMAT_R8G8B8A8_UNORM, 4, rgba, 2, 1, rgbaExpected);

        const std::uint8_t bgra[]{30, 20, 10, 40, 70, 60, 50, 80};
        const std::uint8_t bgraExpected[]{10, 20, 30, 50, 60, 70};
        checkRgb(DXGI_FORMAT_B8G8R8A8_UNORM, 4, bgra, 2, 1, bgraExpected);

        std::uint32_t packed = (1023u) | (512u << 10) | (0u << 20);
        std::uint8_t rgb10[4]{};
        std::memcpy(rgb10, &packed, sizeof(packed));
		const std::uint8_t rgb10Expected[]{255, static_cast<std::uint8_t>((512 * 255 + 511) / 1023), 0};
        checkRgb(DXGI_FORMAT_R10G10B10A2_UNORM, 4, rgb10, 1, 1, rgb10Expected);

        std::uint16_t half[4]{0x3c00, 0, 0, 0};
        std::uint8_t halfBytes[8]{};
        std::memcpy(halfBytes, half, sizeof(half));
        const std::uint8_t halfExpected[]{hydrahook::samples::detail::LinearHalfToSrgbReference(0x3c00), 0, 0};
        checkRgb(DXGI_FORMAT_R16G16B16A16_FLOAT, 8, halfBytes, 1, 1, halfExpected);
    }

int RunCoreAudioTests(bool (*waitForRunning)(HMODULE), bool verifyRecovery,
                      const CoreAudioHooking::AudioSesBuild* candidate = nullptr);

static bool WaitForAudioHooks(HMODULE host)
{
    HydraHookIpcStatus status{};
    return WaitForEngineIpc(host, HydraHookIpcStateRunning, &status, 10000);
}

void RunAudioDspTests();

int main(int argc, char** argv)
{
    if (argc == 3 && (std::strcmp(argv[1], "--verify-audioses-catalog") == 0 ||
        std::strcmp(argv[1], "--check-unsigned-audioses-catalog") == 0))
    {
        const std::filesystem::path path(argv[2]);
        const auto candidate = CoreAudioHooking::ReadAudioCandidate(path);
        if (!candidate || CoreAudioHooking::ReadSignedAudioCatalog(path))
        {
            std::fputs("Expected a readable unsigned AudioSes catalog candidate\n", stderr);
            return 1;
        }
        if (std::strcmp(argv[1], "--verify-audioses-catalog") == 0)
            return RunCoreAudioTests(WaitForAudioHooks, true, &*candidate) == 0 ? 0 : 1;
        return 0;
    }
    if (argc == 4 && std::strcmp(argv[1], "--check-signed-audioses-catalog") == 0)
    {
        const auto candidate = CoreAudioHooking::ReadAudioCandidate(argv[2]);
        const auto trusted = CoreAudioHooking::ReadSignedAudioCatalog(argv[3]);
        return candidate && trusted && !std::memcmp(&*candidate, &*trusted, sizeof(*candidate)) ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--verify-arc-recovery") == 0)
        return RunCoreAudioTests(WaitForAudioHooks, true) == 0 ? 0 : 1;
    if (argc == 2 && std::strcmp(argv[1], "--d3d12-resize-queues") == 0)
    {
        TestD3D12ResizeQueues();
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 3 && (std::strcmp(argv[1], "--verify-dxgi-catalog") == 0 ||
        std::strcmp(argv[1], "--check-unsigned-dxgi-catalog") == 0))
    {
        const std::filesystem::path path(argv[2]);
        const auto candidate = hydrahook::dxgi::ReadCatalogCandidate(path);
        if (!candidate || hydrahook::dxgi::ReadSignedCatalog(path))
        {
            std::fputs("Expected a readable unsigned DXGI catalog candidate\n", stderr);
            return 1;
        }
        if (std::strcmp(argv[1], "--verify-dxgi-catalog") == 0)
            TestD3D12ResizeQueues(&*candidate);
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 4 && std::strcmp(argv[1], "--check-signed-dxgi-catalog") == 0)
    {
        const auto candidate = hydrahook::dxgi::ReadCatalogCandidate(std::filesystem::path(argv[2]));
        const auto signedEntry = hydrahook::dxgi::ReadSignedCatalog(std::filesystem::path(argv[3]));
        if (!candidate || !signedEntry || candidate->CodeView != signedEntry->CodeView ||
            candidate->GetterRva != signedEntry->GetterRva)
        {
            std::fputs("Signed catalog must pass the engine trust check and preserve the tested entry\n", stderr);
            return 1;
        }
        return 0;
    }
    if (argc != 1)
    {
        std::fputs(
            "Usage: HydraHookTests.exe [--verify-arc-recovery | --d3d12-resize-queues | --verify-dxgi-catalog <file> | "
            "--verify-audioses-catalog <file> | --check-unsigned-audioses-catalog <file> | "
            "--check-signed-audioses-catalog <candidate> <signed> | "
            "--check-unsigned-dxgi-catalog <file> | --check-signed-dxgi-catalog <candidate> <signed>]\n", stderr);
        return 2;
    }
    TestDxgiCatalog();
    TestDxgiCatalogReadQueue();
    TestInitHelpers();
    TestSrwLock();
    Check(HydraHookEngineGetVerifiedD3D12CommandQueue(nullptr) == nullptr,
          "strict D3D12 queue lookup rejects a missing swap chain", __FILE__, __LINE__);
    TestD3D12ResizeQueues();
    TestEngineHandles();
    TestAsyncLoggingCycle();
    TestOverlayDrawStatsDeferredLog();
    TestRgbReadbackLutAndFormats();
    TestHooks();
    TestActivityTracker();
    TestUtilities();
    TestExceptions();
    TestCrashHandler();
    TestFrameRate();
    TestKeyToggle();
    TestFpsConfig();
    TestResettableInitGuard();
    TestWindowProcHook();
    TestOverlayReleaseClaim();
    TestShutdownGuard();
    TestResettableOnce();
    TestHookReapply();
    TestUnhookRehookHandles();
    TestThreadQuitOptOut();
    TestEngineIpcLifecycle();
    RunAudioDspTests();
    g_failures += RunCoreAudioTests(WaitForAudioHooks, false);

    if (g_failures != 0)
    {
        std::fprintf(stderr, "%d assertion(s) failed\n", g_failures);
        return 1;
    }

    std::puts("HydraHookTests passed");
    return 0;
}
