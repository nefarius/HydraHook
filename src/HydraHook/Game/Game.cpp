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

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <Utils/Hook.h>

#include "Game.h"
#include "DxgiCatalog.h"
#include "Shutdown.h"
#include "Utils/Global.h"
#include "Exceptions.hpp"
#include "CrashHandler.h"
using namespace HydraHook::Core::Exceptions;

//
// Hooking helper sub-systems
// 
#include <Game/Hook/Direct3D9.h>
#include <Game/Hook/Direct3D9Ex.h>
#include <Game/Hook/DXGI.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <Game/Hook/Direct3D10.h>
#include <Game/Hook/Direct3D11.h>
#include <Game/Hook/Direct3D12.h>
#include <Game/Hook/AudioRenderClientHook.h>

//
// Public
// 
#include "HydraHook/Engine/HydraHookCore.h"
#include "HydraHook/Engine/HydraHookDirect3D9.h"
#include "HydraHook/Engine/HydraHookDirect3D10.h"
#include "HydraHook/Engine/HydraHookDirect3D11.h"
#include "HydraHook/Engine/HydraHookDirect3D12.h"
#include "HydraHook/Engine/HydraHookCoreAudio.h"

//
// Internal
// 
#include "Engine.h"
#include "Utils/SrwLock.h"

//
// STL
// 
#include <memory>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

//
// Logging
//
#include <spdlog/spdlog.h>

thread_local bool g_releasingWorkerReference = false;

#if defined(_M_X64) && !defined(_M_ARM64EC)
static bool StartCatalogReader(LPTHREAD_START_ROUTINE reader)
{
	// Only the new thread claims ownership. A later rehook can retry if
	// startup is interrupted before the reader reaches its entry point.
	// The separate module reference protects a stalled reader after engine shutdown.
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
		reinterpret_cast<LPCWSTR>(reader), &module))
	{
		const HANDLE thread = CreateThread(nullptr, 0, reader, module, 0, nullptr);
		if (thread)
		{
			CloseHandle(thread);
			return true;
		}
		g_releasingWorkerReference = true;
		FreeLibrary(module);
		g_releasingWorkerReference = false;
	}
	return false;
}

#ifndef HYDRAHOOK_NO_COREAUDIO
static DWORD WINAPI ReadAudioCatalogOnWorker(void* context)
{
	CoreAudioHooking::ReadPendingCatalog();
	g_releasingWorkerReference = true;
	FreeLibraryAndExitThread(static_cast<HMODULE>(context), 0);
}
#endif
#endif

#ifndef HYDRAHOOK_NO_D3D12
static SRWLOCK g_d3d12QueueMapLock = SRWLOCK_INIT;
static std::unordered_map<IDXGISwapChain*, ID3D12CommandQueue*> g_d3d12SwapChainToQueue;
/// Runtime capture: device -> queue (for mid-process injection when CreateSwapChain already ran)
static std::unordered_map<ID3D12Device*, ID3D12CommandQueue*> g_d3d12DeviceToQueue;
static std::atomic<ID3D12CommandQueue*> g_lastObservedDirectQueue{nullptr};

enum class DxgiModuleStatus : std::uint32_t
{
	Unknown = 0,
	Unsupported = 1,
	Supported = 2,
	WaitingForCatalog = 3
};
static std::atomic<std::uint32_t> g_dxgiModuleStatus{static_cast<std::uint32_t>(DxgiModuleStatus::Unknown)};
static std::atomic<const BYTE*> g_dxgiGetterAddress{nullptr};

static void ResetDxgiModuleCache() noexcept
{
	g_dxgiModuleStatus.store(static_cast<std::uint32_t>(DxgiModuleStatus::Unknown), std::memory_order_relaxed);
	g_dxgiGetterAddress.store(nullptr, std::memory_order_relaxed);
}

#if defined(_M_X64) && !defined(_M_ARM64EC)
static SRWLOCK g_dxgiCatalogLock = SRWLOCK_INIT;
static hydrahook::dxgi::CatalogReadQueue g_dxgiCatalog;

static DWORD WINAPI ReadDxgiCatalogOnWorker(void* context)
{
	std::optional<std::uint64_t> generation;
	{
		SrwExclusiveLock lock(&g_dxgiCatalogLock);
		generation = g_dxgiCatalog.Claim();
	}
	while (generation)
	{
		std::optional<hydrahook::dxgi::CatalogEntry> entry;
		try
		{
			entry = hydrahook::dxgi::ReadUserCatalog();
		}
		catch (const std::exception&)
		{
			// A catalog read failure leaves the built-in support available.
		}

		SrwExclusiveLock lock(&g_dxgiCatalogLock);
		generation = g_dxgiCatalog.Finish(*generation, entry);
	}
	g_releasingWorkerReference = true;
	FreeLibraryAndExitThread(static_cast<HMODULE>(context), 0);
}

static void StartDxgiCatalogRead(bool enabled)
{
	std::optional<std::uint64_t> launch;
	{
		SrwExclusiveLock lock(&g_dxgiCatalogLock);
		launch = g_dxgiCatalog.Request(enabled);
		ResetDxgiModuleCache();
	}
	if (!launch)
		return;

	if (StartCatalogReader(ReadDxgiCatalogOnWorker))
		return;
	SrwExclusiveLock lock(&g_dxgiCatalogLock);
	g_dxgiCatalog.StartFailed(*launch);
}
#endif

static void RecordD3D12SwapChainQueue(IDXGISwapChain* chain, ID3D12CommandQueue* queue)
{
	ID3D12CommandQueue* displaced = nullptr;
	{
		SrwExclusiveLock lock(&g_d3d12QueueMapLock);
		if (const auto it = g_d3d12SwapChainToQueue.find(chain); it != g_d3d12SwapChainToQueue.end())
		{
			displaced = it->second;
			g_d3d12SwapChainToQueue.erase(it);
		}
		if (queue)
		{
			g_d3d12SwapChainToQueue.emplace(chain, queue);
			queue->AddRef();
		}
	}
	if (displaced)
		displaced->Release();
}

static void D3D12_ReleaseQueueMaps()
{
	std::vector<ID3D12CommandQueue*> queues;
	{
		SrwExclusiveLock lock(&g_d3d12QueueMapLock);
		queues.reserve(g_d3d12SwapChainToQueue.size() + g_d3d12DeviceToQueue.size());
		for (auto& kv : g_d3d12SwapChainToQueue)
		{
			if (kv.second)
				queues.push_back(kv.second);
		}
		g_d3d12SwapChainToQueue.clear();
		for (auto& kv : g_d3d12DeviceToQueue)
		{
			if (kv.second)
				queues.push_back(kv.second);
		}
		g_d3d12DeviceToQueue.clear();
		g_lastObservedDirectQueue.store(nullptr, std::memory_order_release);
	}
	for (auto* queue : queues)
		queue->Release();
#if defined(_M_X64) && !defined(_M_ARM64EC)
	SrwExclusiveLock catalogLock(&g_dxgiCatalogLock);
	g_dxgiCatalog.Request(false);
#endif
	ResetDxgiModuleCache();
}
#endif

//
// Internal flow-control hooks (file scope for PerformShutdownCleanup access)
//
static Hook<CallConvention::stdcall_t, VOID, UINT> g_exitProcessHook;
static Hook<CallConvention::stdcall_t, void, int> g_postQuitMessageHook;
static Hook<CallConvention::stdcall_t, BOOL, HMODULE> g_freeLibraryHook;
// PostQuitMessage waits for the worker and cannot participate in its callback
// drain. Explicit unload must still wait for the quit handler to return.
static SRWLOCK g_quitHandlerLock = SRWLOCK_INIT;
static std::atomic<unsigned> g_quitEntries{0};
struct QuitEntry
{
	QuitEntry() noexcept { ++g_quitEntries; }
	~QuitEntry() { --g_quitEntries; }
};
static std::atomic<HMODULE> g_freeLibraryTarget{nullptr};
static std::atomic<HMODULE> g_freeLibraryHost{nullptr};

//
// Per-run worker state. File scope so hook lambdas can reach it and so every
// worker run (initial hook or rehook) starts from a clean slate.
//
static PHYDRAHOOK_ENGINE engine = nullptr;

#ifndef HYDRAHOOK_NO_COREAUDIO
// InitializeSharedAudioStream can be called through a different interface
// pointer than GetService. Resolve COM identity only during stream setup.
static Microsoft::WRL::ComPtr<IUnknown> ArcIdentity(IAudioClient* client)
{
	Microsoft::WRL::ComPtr<IUnknown> identity;
	client->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
	return identity;
}

// Snapshot both halves and the constructed context together. Never wait for
// registration or hold the publication lock across user code or WASAPI.
struct ArcCallbacks
{
	HYDRAHOOK_ARC_EVENT_CALLBACKS table{};
	PVOID context{};

	explicit ArcCallbacks(bool invoke) noexcept
	{
		if (!invoke || CoreAudioHooking::probing)
			return;
		SrwTrySharedLock lock(&engine->ArcCallbackLock);
		if (!lock)
			return;
		table = engine->EventsARC;
		context = engine->ArcContext;
		if (context)
			engine->ArcContextUsers.fetch_add(1, std::memory_order_relaxed);
	}
	~ArcCallbacks()
	{
		if (context)
			engine->ArcContextUsers.fetch_sub(1, std::memory_order_release);
	}
	ArcCallbacks(const ArcCallbacks&) = delete;
	ArcCallbacks& operator=(const ArcCallbacks&) = delete;
};

template<bool Getting, class Target, class Pre, class Post, class Arg>
static HRESULT DispatchArcBuffer(Target& target, Pre before, Post after,
	IAudioRenderClient* client, UINT32 frames, Arg arg)
{
	HookActivityTracker::Guard guard;
	const ArcCallbacks callbacks(guard.invoke);
	CoreAudioHooking::PacketScope packet(CoreAudioHooking::Packet{});
	if constexpr (!Getting)
		CoreAudioHooking::current = CoreAudioHooking::Consume(client);
	if (auto pre = callbacks.table.*before)
	{
		HYDRAHOOK_EVT_PRE_EXTENSION extension;
		HYDRAHOOK_EVT_PRE_EXTENSION_INIT(&extension, engine, callbacks.context);
		pre(client, frames, arg, &extension);
	}
	CoreAudioHooking::current = {};
	const HRESULT result = target.call_orig(client, frames, arg);
	if constexpr (Getting)
	{
		if (result == S_OK && frames)
			CoreAudioHooking::current = CoreAudioHooking::Acquire(client);
	}
	if (auto post = callbacks.table.*after)
	{
		HYDRAHOOK_EVT_POST_EXTENSION extension;
		HYDRAHOOK_EVT_POST_EXTENSION_INIT(&extension, engine, callbacks.context);
		ArcPostCallbackScope scope(&extension, result);
		post(client, frames, arg, &extension);
	}
	return result;
}
#endif

/// Once-per-hook announcements; re-armed at the start of every worker run.
static struct HookAnnouncements
{
	ResettableOnce present9, reset9, endScene9, reset9Ex;
	ResettableOnce present10, resizeTarget10, resizeBuffers10;
	ResettableOnce present11, resizeTarget11, resizeBuffers11;
	ResettableOnce present12, resizeTarget12, resizeBuffers12;
	ResettableOnce resizeBuffers1D3D12, resizeBuffers1D3D11, resizeBuffers1D3D10;

	void reset_all()
	{
		present9.reset(); reset9.reset(); endScene9.reset(); reset9Ex.reset();
		present10.reset(); resizeTarget10.reset(); resizeBuffers10.reset();
		present11.reset(); resizeTarget11.reset(); resizeBuffers11.reset();
		present12.reset(); resizeTarget12.reset(); resizeBuffers12.reset();
		resizeBuffers1D3D12.reset(); resizeBuffers1D3D11.reset(); resizeBuffers1D3D10.reset();
	}
} g_announce;

static std::shared_ptr<spdlog::logger> g_logGame;
static std::shared_ptr<spdlog::logger> g_logD3D9;
static std::shared_ptr<spdlog::logger> g_logD3D10;
static std::shared_ptr<spdlog::logger> g_logD3D11;
static std::shared_ptr<spdlog::logger> g_logD3D12;

static void BindChannelLoggers()
{
	auto base = spdlog::get("HYDRAHOOK");
	if (!base)
		return;
	g_logGame = base->clone("game");
	g_logD3D9 = base->clone("d3d9");
	g_logD3D10 = base->clone("d3d10");
	g_logD3D11 = base->clone("d3d11");
	g_logD3D12 = base->clone("d3d12");
}

static void ClearChannelLoggers()
{
	g_logGame.reset();
	g_logD3D9.reset();
	g_logD3D10.reset();
	g_logD3D11.reset();
	g_logD3D12.reset();
}

/// True when this swap chain was created for TDevice and that API is enabled.
template <typename TDevice>
bool DispatchSwapChainDevice(IDXGISwapChain* chain, BOOL enabled)
{
	if (!enabled || !chain)
		return false;

	TDevice* device = nullptr;
	if (FAILED(chain->GetDevice(IID_PPV_ARGS(&device))) || !device)
		return false;

	device->Release();
	return true;
}

enum class DxgiRuntime
{
	None,
	D3D10,
	D3D11,
	D3D12
};

DxgiRuntime DetectDxgiRuntime(IDXGISwapChain* chain)
{
	if (!chain || !engine)
		return DxgiRuntime::None;

	const auto version = engine->GameVersion.load(std::memory_order_acquire);
	auto probe = [&](HYDRAHOOK_D3D_VERSION candidate) -> DxgiRuntime
	{
		switch (candidate)
		{
#ifndef HYDRAHOOK_NO_D3D12
		case HydraHookDirect3DVersion12:
			if (DispatchSwapChainDevice<ID3D12Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D12))
				return DxgiRuntime::D3D12;
			break;
#endif
#ifndef HYDRAHOOK_NO_D3D11
		case HydraHookDirect3DVersion11:
			if (DispatchSwapChainDevice<ID3D11Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D11))
				return DxgiRuntime::D3D11;
			break;
#endif
#ifndef HYDRAHOOK_NO_D3D10
		case HydraHookDirect3DVersion10:
			if (DispatchSwapChainDevice<ID3D10Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D10))
				return DxgiRuntime::D3D10;
			break;
#endif
		default:
			break;
		}
		return DxgiRuntime::None;
	};

	if (version != HydraHookDirect3DVersionUnknown)
	{
		if (const auto hit = probe(version); hit != DxgiRuntime::None)
			return hit;
	}

	static constexpr HYDRAHOOK_D3D_VERSION kOrder[] = {
		HydraHookDirect3DVersion12,
		HydraHookDirect3DVersion11,
		HydraHookDirect3DVersion10
	};
	for (const auto candidate : kOrder)
	{
		if (candidate == version)
			continue;
		if (const auto hit = probe(candidate); hit != DxgiRuntime::None)
			return hit;
	}
	return DxgiRuntime::None;
}

std::uint32_t IpcShutdownOrigin(ShutdownOrigin origin)
{
	switch (origin)
	{
	case ShutdownOrigin::ExitProcessHook:
		return HydraHookIpcShutdownOriginExitProcess;
	case ShutdownOrigin::PostQuitMessageHook:
		return HydraHookIpcShutdownOriginPostQuitMessage;
	case ShutdownOrigin::FreeLibraryHook:
		return HydraHookIpcShutdownOriginFreeLibrary;
	case ShutdownOrigin::DllMainProcessDetach:
		return HydraHookIpcShutdownOriginDllMainDetach;
	case ShutdownOrigin::ManualUnhook:
		return HydraHookIpcShutdownOriginManualUnhook;
	default:
		return HydraHookIpcShutdownOriginNone;
	}
}

void PerformShutdownCleanup(PHYDRAHOOK_ENGINE engine, ShutdownOrigin origin)
{
	if (engine->ShutdownCleanupDone.exchange(true))
		return;

	const std::uint32_t ipcOrigin = IpcShutdownOrigin(origin);
	engine->LastShutdownOrigin.store(ipcOrigin, std::memory_order_release);
	HydraHookIpcPublish(engine, HydraHookIpcStateShuttingDown, ipcOrigin,
	                    static_cast<std::uint32_t>(engine->GameVersion.load(std::memory_order_acquire)), 0);

	auto logChannel = "shutdown";
	auto logMessage = "Performing pre-DLL-detach clean-up tasks";
	switch (origin)
	{
	case ShutdownOrigin::ExitProcessHook:
		logChannel = "process";
		logMessage = "Host process is terminating, performing pre-DLL-detach clean-up tasks";
		break;
	case ShutdownOrigin::PostQuitMessageHook:
		logChannel = "quit";
		logMessage = "WM_QUIT was fired, performing pre-DLL-detach clean-up tasks";
		break;
	case ShutdownOrigin::FreeLibraryHook:
		logChannel = "unload";
		logMessage = "FreeLibrary called for HydraHook DLL, performing pre-unload clean-up tasks";
		break;
	case ShutdownOrigin::DllMainProcessDetach:
		logChannel = "detach";
		break;
	case ShutdownOrigin::ManualUnhook:
		logChannel = "unhook";
		logMessage = "HydraHookEngineUnhook called, removing hooks and stopping the worker";
		break;
	}

	std::shared_ptr<spdlog::logger> logger;
	if (origin != ShutdownOrigin::DllMainProcessDetach)
	{
		logger = HydraHookCloneRegisteredLogger(logChannel);
		if (logger)
			logger->info(logMessage);
	}

	if (origin == ShutdownOrigin::ExitProcessHook)
	{
		g_postQuitMessageHook.remove_nothrow();
		g_freeLibraryHook.remove_nothrow();
	}
	else if (origin == ShutdownOrigin::PostQuitMessageHook)
	{
		g_exitProcessHook.remove_nothrow();
		// Stop new callbacks even if a probe is still initializing.
		HookActivityTracker::shutdown();
		SrwExclusiveLock quit(&g_quitHandlerLock);
		g_postQuitMessageHook.remove_nothrow();
	}
	else if (origin == ShutdownOrigin::FreeLibraryHook)
	{
		// Detach the quit hook under its entry gate at final unload.
		g_exitProcessHook.remove_nothrow();
	}
	else if (origin == ShutdownOrigin::DllMainProcessDetach)
	{
		g_postQuitMessageHook.remove_nothrow();
		g_exitProcessHook.remove_nothrow();
		g_freeLibraryHook.remove_nothrow();
	}

	else if (origin == ShutdownOrigin::ManualUnhook)
	{
		// The worker removes every hook (including the flow-control ones) on its own
		// thread; touching Detours from here could race a worker still installing hooks.
		engine->SkipDllUnloadOnExit.store(true, std::memory_order_release);
	}

	if (origin != ShutdownOrigin::DllMainProcessDetach && origin != ShutdownOrigin::ManualUnhook
		&& engine->EngineConfig.EvtHydraHookGamePreExit)
	{
		engine->EngineConfig.EvtHydraHookGamePreExit(engine);
	}

	const auto ret = SetEvent(engine->EngineCancellationEvent);
	if (!ret && logger)
	{
		logger->error("SetEvent failed: {}", GetLastError());
	}

	// wait on thread shutdown or check state
	// A manual unhook waits long enough for HookActivityTracker::drain (5000 ms)
	const DWORD waitTimeout = origin == ShutdownOrigin::DllMainProcessDetach
		                          ? 0
		                          : (origin == ShutdownOrigin::ManualUnhook ? 8000 : 6500);
	const auto result = WaitForSingleObject(engine->EngineThread, waitTimeout);

	switch (result)
	{
	case WAIT_ABANDONED:
		if (logger)
			logger->error("Unknown state, host process might crash");
		break;
	case WAIT_OBJECT_0:
		if (logger)
			logger->info("Thread shutdown complete");
		break;
	case WAIT_TIMEOUT:
		if (origin == ShutdownOrigin::ManualUnhook)
		{
			// Never terminate on a manual unhook: the caller keeps the engine and can retry
			if (logger)
				logger->error("Thread hasn't finished clean-up within expected time, unhook incomplete");
		}
		else if (origin == ShutdownOrigin::FreeLibraryHook || origin == ShutdownOrigin::PostQuitMessageHook)
		{
			if (logger)
				logger->error("Thread hasn't finished clean-up within expected time, unload incomplete");
		}
		else if (origin != ShutdownOrigin::DllMainProcessDetach)
		{
			TerminateThread(engine->EngineThread, 0);
			if (logger)
				logger->error("Thread hasn't finished clean-up within expected time, terminating");
		}
		break;
	case WAIT_FAILED:
		if (logger)
			logger->error("Unknown error, host process might crash");
		break;
	default:
		if (origin != ShutdownOrigin::DllMainProcessDetach && origin != ShutdownOrigin::ManualUnhook
			&& origin != ShutdownOrigin::FreeLibraryHook && origin != ShutdownOrigin::PostQuitMessageHook)
		{
			TerminateThread(engine->EngineThread, 0);
		}
		if (logger)
			logger->error("Unexpected return value");
		break;
	}
}

DWORD WINAPI HydraHookMainThread(LPVOID Params)
{
	engine = reinterpret_cast<PHYDRAHOOK_ENGINE>(Params);
	g_announce.reset_all();
#ifndef HYDRAHOOK_NO_D3D12
	{
#if defined(_M_X64) && !defined(_M_ARM64EC)
		SrwExclusiveLock lock(&g_dxgiCatalogLock);
#endif
		ResetDxgiModuleCache();
	}
#endif
	HydraHookLoggingEnableAsync();
	BindChannelLoggers();
	auto logger = g_logGame;
	if (!logger)
		logger = spdlog::get("HYDRAHOOK");
	const auto& config = engine->EngineConfig;


	if (config.CrashHandler.IsEnabled)
	{
		HydraHookCrashHandlerInstallThreadSEH();
		logger->info("Per-thread SEH translator installed on engine worker thread");
	}

	logger->info("Library loaded into {}", HydraHook::Core::Util::process_name());

	logger->info("Library enabled");

	// 
	// D3D9 Hooks
	// 
#ifndef HYDRAHOOK_NO_D3D9
	static Hook<CallConvention::stdcall_t, HRESULT, LPDIRECT3DDEVICE9, CONST RECT*, CONST RECT*, HWND, CONST RGNDATA*>
		present9Hook;
	static Hook<CallConvention::stdcall_t, HRESULT, LPDIRECT3DDEVICE9, D3DPRESENT_PARAMETERS*> reset9Hook;
	static Hook<CallConvention::stdcall_t, HRESULT, LPDIRECT3DDEVICE9> endScene9Hook;

	// 
	// D3D9Ex Hooks
	// 
	static Hook<CallConvention::stdcall_t, HRESULT, LPDIRECT3DDEVICE9EX, CONST RECT*, CONST RECT*, HWND, CONST RGNDATA*,
	            DWORD> present9ExHook;
	static Hook<CallConvention::stdcall_t, HRESULT, LPDIRECT3DDEVICE9EX, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*>
		reset9ExHook;
#else
	logger->info("Direct3D 9 hooking disabled at compile time");
#endif

	//
	// DXGI Hooks (shared across D3D10/11/12; one Detours hook per vtable slot)
	//
	static Hook<CallConvention::stdcall_t, HRESULT, IDXGISwapChain*, UINT, UINT> swapChainPresentHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IDXGISwapChain*, const DXGI_MODE_DESC*> swapChainResizeTargetHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT>
		swapChainResizeBuffersHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*>
		swapChainPresent1Hook;
	static Hook<CallConvention::stdcall_t, HRESULT, IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*,
	            IUnknown* const*> swapChainResizeBuffers1Hook;

#ifdef HYDRAHOOK_NO_D3D10
	logger->info("Direct3D 10 hooking disabled at compile time");
#endif
#ifdef HYDRAHOOK_NO_D3D11
	logger->info("Direct3D 11 hooking disabled at compile time");
#endif

	// 
	// D3D12 Queue Capture Hooks
	// 
#ifndef HYDRAHOOK_NO_D3D12
	static Hook<CallConvention::stdcall_t, HRESULT, IUnknown*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**>
		createSwapChain12Hook;
	static Hook<CallConvention::stdcall_t, HRESULT, IUnknown*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const
	            DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**> createSwapChainForHwnd12Hook;
	static Hook<CallConvention::stdcall_t, void, ID3D12CommandQueue*, UINT, ID3D12CommandList* const*>
		executeCommandLists12Hook;
#else
	logger->info("Direct3D 12 hooking disabled at compile time");
#endif

	// 
	// Core Audio Hooks
	// 
#ifndef HYDRAHOOK_NO_COREAUDIO
	static Hook<CallConvention::stdcall_t, HRESULT, IAudioClient*, AUDCLNT_SHAREMODE, DWORD,
	            REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID> arcInitializeHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IAudioClient3*, DWORD, UINT32,
	            const WAVEFORMATEX*, LPCGUID> arcSharedHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IAudioClient*, REFIID, void**> arcServiceHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IAudioRenderClient*, UINT32, BYTE**> arcGetBufferHook;
	static Hook<CallConvention::stdcall_t, HRESULT, IAudioRenderClient*, UINT32, DWORD> arcReleaseBufferHook;
#else
	logger->info("Core Audio hooking disabled at compile time");
#endif

	/*
	 * This is a bit of a gamble but ExitProcess is expected to be implicitly called
	 * _before_ the injected DLL gets unloaded (without proper call to FreeLibrary)
	 * and by hooking it we get a chance to gracefully shutdown and free resources
	 * which might otherwise become victim to a termination race condition and DLL
	 * loader-lock restrictions.
	 */
	try
	{
		if (!g_exitProcessHook.is_applied())
		g_exitProcessHook.apply((size_t)ExitProcess, [](UINT uExitCode)
		{
			PerformShutdownCleanup(engine, ShutdownOrigin::ExitProcessHook);
			g_exitProcessHook.call_orig(uExitCode);
		});
	}
	catch (DetourException& ex)
	{
		logger->error("Failed to hook ExitProcess: {}", ex.what());
	}

	/*
	 * Hooking FreeLibrary allows detection of explicit host-initiated DLL unload.
	 * When the host calls FreeLibrary on our module, we perform graceful shutdown
	 * before the actual unload, avoiding loader-lock and termination race issues.
	 */
	try
	{
		if (!g_freeLibraryHook.is_applied())
		{
			g_freeLibraryHost.store(engine->HostInstance, std::memory_order_relaxed);
			g_freeLibraryTarget.store(engine->DllModule, std::memory_order_release);
			g_freeLibraryHook.apply((size_t)FreeLibrary, [](HMODULE hLibModule) -> BOOL
			{
				if (g_releasingWorkerReference)
					return g_freeLibraryHook.call_orig(hLibModule);
				if (hLibModule == g_freeLibraryTarget.load(std::memory_order_acquire))
				{
					// Look up the engine in the destruction path. Other FreeLibrary calls
					// can safely inspect the published module identity without an engine pointer.
					if (g_quitEntries.load() != 0 || HydraHookEngineDestroyBeforeUnload(g_freeLibraryHost.load(std::memory_order_relaxed),
						[]() noexcept {
							SrwTryExclusiveLock quit(&g_quitHandlerLock);
							return quit && g_postQuitMessageHook.remove_nothrow()
								&& g_quitEntries.load() == 0 && g_freeLibraryHook.remove_nothrow();
						}) != HYDRAHOOK_ERROR_NONE)
					{
						SetLastError(ERROR_BUSY);
						return FALSE;
					}
					// FreeLibraryAndExitThread does not return. The remote thread's exit code is
					// this value. The injector treats 0 as a failed FreeLibrary, so report TRUE,
					// which is what a successful FreeLibrary returns.
					FreeLibraryAndExitThread(hLibModule, TRUE);
				}
				HookActivityTracker::Guard activity;
				return g_freeLibraryHook.call_orig(hLibModule);
			});
		}
	}
	catch (DetourException& ex)
	{
		logger->error("Failed to hook FreeLibrary: {}", ex.what());
	}

	// ShutdownCleanupDone is latched. Polling the auto-reset event here would
	// consume the signal needed by the common teardown path.
	const auto stopping = [] { return engine->ShutdownCleanupDone.load(); };
	// Never stop a running host on a thread quit without a recovery path.
	try
	{
		SrwExclusiveLock quitGate(&g_quitHandlerLock);
		if (!stopping() && !config.Shutdown.DisableThreadQuitMonitoring
			&& engine->IpcStateView && engine->RehookWait && engine->RehookEvent
			&& g_freeLibraryHook.is_applied() && !g_postQuitMessageHook.is_applied())
			g_postQuitMessageHook.apply((size_t)PostQuitMessage, [](int nExitCode)
			{
				QuitEntry entry;
				{
					SrwSharedLock quit(&g_quitHandlerLock);
					g_postQuitMessageHook.call_orig(nExitCode);
					if (!g_postQuitMessageHook.is_applied())
						return;
				}
				PerformShutdownCleanup(engine, ShutdownOrigin::PostQuitMessageHook);
			});
	}
	catch (DetourException& ex)
	{
		logger->error("Failed to hook PostQuitMessage: {}", ex.what());
	}

	// A probe can block across cancellation. Check again at each installation.
	const auto install = [&](auto& hook, auto target, auto callback)
	{
		if (!stopping())
			hook.apply(target, callback);
	};

#pragma region D3D9

#ifndef HYDRAHOOK_NO_D3D9

	if (!stopping() && config.Direct3D.HookDirect3D9)
	{
		try
		{
			const std::unique_ptr<Direct3D9Hooking::Direct3D9Ex> d3dEx(new Direct3D9Hooking::Direct3D9Ex);

			logger->info("Hooking IDirect3DDevice9Ex::Present");

			install(present9Hook, d3dEx->vtable()[Direct3D9Hooking::Present], [](
			                   LPDIRECT3DDEVICE9 dev,
			                   CONST RECT* a1,
			                   CONST RECT* a2,
			                   HWND a3,
			                   CONST RGNDATA* a4
		                   ) -> HRESULT
			                   {
				                   HookActivityTracker::Guard guard;

				                   if (guard.invoke)
				                   {
					                   StoreRenderPipelinePtr(engine->RenderPipeline.pD3D9Device, dev); // Keep the lookup current for further devices.
					                   g_announce.present9.call([&pDev = dev]()
					                   {
						                   if (g_logD3D9) g_logD3D9->info(
							                   "++ IDirect3DDevice9Ex::Present called");

						                   StoreRenderPipelinePtr(engine->RenderPipeline.pD3D9Device, pDev);

						                   INVOKE_HYDRAHOOK_GAME_HOOKED(engine, HydraHookDirect3DVersion9);
					                   });

					                   INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PrePresent, dev, a1, a2, a3, a4);
				                   }

				                   const auto ret = present9Hook.call_orig(dev, a1, a2, a3, a4);

				                   if (guard.invoke)
				                   {
					                   INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PostPresent, dev, a1, a2, a3, a4);
				                   }

				                   return ret;
			                   });

			logger->info("Hooking IDirect3DDevice9Ex::Reset");

			install(reset9Hook, d3dEx->vtable()[Direct3D9Hooking::Reset], [](
			                 LPDIRECT3DDEVICE9 dev,
			                 D3DPRESENT_PARAMETERS* pp
		                 ) -> HRESULT
			                 {
				                 HookActivityTracker::Guard guard;

				                 if (guard.invoke)
				                 {
					                 g_announce.reset9.call([]()
					                 {
						                 if (g_logD3D9) g_logD3D9->info(
							                 "++ IDirect3DDevice9Ex::Reset called");
					                 });

					                 INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PreReset, dev, pp);
				                 }

				                 const auto ret = reset9Hook.call_orig(dev, pp);

				                 if (guard.invoke)
				                 {
					                 INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PostReset, dev, pp);
				                 }

				                 return ret;
			                 });

			logger->info("Hooking IDirect3DDevice9Ex::EndScene");

			install(endScene9Hook, d3dEx->vtable()[Direct3D9Hooking::EndScene], [](
			                    LPDIRECT3DDEVICE9 dev
		                    ) -> HRESULT
			                    {
				                    HookActivityTracker::Guard guard;

				                    if (guard.invoke)
				                    {
					                    g_announce.endScene9.call([]()
					                    {
						                    if (g_logD3D9) g_logD3D9->info(
							                    "++ IDirect3DDevice9Ex::EndScene called");
					                    });

					                    INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PreEndScene, dev);
				                    }

				                    const auto ret = endScene9Hook.call_orig(dev);

				                    if (guard.invoke)
				                    {
					                    INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PostEndScene, dev);
				                    }

				                    return ret;
			                    });

			logger->info("Hooking IDirect3DDevice9Ex::PresentEx");

			install(present9ExHook, d3dEx->vtable()[Direct3D9Hooking::PresentEx], [](
			                     LPDIRECT3DDEVICE9EX dev,
			                     CONST RECT* a1,
			                     CONST RECT* a2,
			                     HWND a3,
			                     CONST RGNDATA* a4,
			                     DWORD a5
		                     ) -> HRESULT
			                     {
				                     HookActivityTracker::Guard guard;

				                     if (guard.invoke)
				                     {
					                     StoreRenderPipelinePtr(engine->RenderPipeline.pD3D9ExDevice, dev); // Keep the lookup current for further devices.
					                     g_announce.present9.call([&pDev = dev]()
					                     {
						                     if (g_logD3D9) g_logD3D9->info(
							                     "++ IDirect3DDevice9Ex::PresentEx called");

						                     StoreRenderPipelinePtr(engine->RenderPipeline.pD3D9ExDevice, pDev);

						                     INVOKE_HYDRAHOOK_GAME_HOOKED(engine, HydraHookDirect3DVersion9);
					                     });

					                     INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PrePresentEx, dev, a1, a2, a3, a4,
					                                          a5);
				                     }

				                     const auto ret = present9ExHook.call_orig(dev, a1, a2, a3, a4, a5);

				                     if (guard.invoke)
				                     {
					                     INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PostPresentEx, dev, a1, a2, a3,
					                                          a4,
					                                          a5);
				                     }

				                     return ret;
			                     });

			logger->info("Hooking IDirect3DDevice9Ex::ResetEx");

			install(reset9ExHook, d3dEx->vtable()[Direct3D9Hooking::ResetEx], [](
			                   LPDIRECT3DDEVICE9EX dev,
			                   D3DPRESENT_PARAMETERS* pp,
			                   D3DDISPLAYMODEEX* ppp
		                   ) -> HRESULT
			                   {
				                   HookActivityTracker::Guard guard;

				                   if (guard.invoke)
				                   {
					                   g_announce.reset9Ex.call([]()
					                   {
						                   if (g_logD3D9) g_logD3D9->info(
							                   "++ IDirect3DDevice9Ex::ResetEx called");
					                   });

					                   INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PreResetEx, dev, pp, ppp);
				                   }

				                   const auto ret = reset9ExHook.call_orig(dev, pp, ppp);

				                   if (guard.invoke)
				                   {
					                   INVOKE_D3D9_CALLBACK(engine, EvtHydraHookD3D9PostResetEx, dev, pp, ppp);
				                   }

				                   return ret;
			                   });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking D3D9Ex failed: {}", ex.what());
		}
		catch (ModuleNotFoundException& ex)
		{
			logger->warn("Module not found: {}", ex.what());
		}
		catch (RuntimeException& ex)
		{
			logger->error("D3D9(Ex) runtime error: {}", ex.what());
		}
	}

#endif

#pragma endregion

#pragma region DXGI / D3D10 / D3D11 / D3D12

	size_t dxgiPresentAddress = 0;
	size_t dxgiResizeTargetAddress = 0;
	size_t dxgiResizeBuffersAddress = 0;
	size_t dxgiPresent1Address = 0;
	size_t dxgiResizeBuffers1Address = 0;

	const auto captureDxgiVtable = [&](const std::vector<size_t>& vtable)
	{
		if (dxgiPresentAddress == 0 && vtable.size() > static_cast<size_t>(DXGIHooking::Present))
			dxgiPresentAddress = vtable[DXGIHooking::Present];
		if (dxgiResizeTargetAddress == 0 && vtable.size() > static_cast<size_t>(DXGIHooking::ResizeTarget))
			dxgiResizeTargetAddress = vtable[DXGIHooking::ResizeTarget];
		if (dxgiResizeBuffersAddress == 0 && vtable.size() > static_cast<size_t>(DXGIHooking::ResizeBuffers))
			dxgiResizeBuffersAddress = vtable[DXGIHooking::ResizeBuffers];
		if (dxgiPresent1Address == 0 && vtable.size() > static_cast<size_t>(
			DXGIHooking::DXGI1::DXGISwapChain1VTbl::Present1))
			dxgiPresent1Address = vtable[DXGIHooking::DXGI1::Present1];
		if (dxgiResizeBuffers1Address == 0 && vtable.size() > static_cast<size_t>(
			DXGIHooking::DXGI3::ResizeBuffers1))
			dxgiResizeBuffers1Address = vtable[DXGIHooking::DXGI3::ResizeBuffers1];
	};

#ifndef HYDRAHOOK_NO_D3D12
	size_t d3d12ExecuteCommandListsAddress = 0;
	HMODULE ownedDxgiModule = nullptr;

	if (!stopping() && config.Direct3D.HookDirect3D12)
	{
		// Install early-injection factory hooks BEFORE probing so concurrent game
		// swap-chain creation on other threads is captured while the worker probes.
		// Load system dxgi.dll if not already loaded so early injection before DXGI
		// loads still captures the swap chain's presentation queue.
		// Only this thread's temporary probe swap chains are suppressed via thread_local.
		try
		{
			IDXGIFactory2* pFactory = nullptr;
			HMODULE hModDXGI = GetModuleHandleW(L"dxgi.dll");
			if (!hModDXGI)
			{
				ownedDxgiModule = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
				hModDXGI = ownedDxgiModule;
			}
			HRESULT hrFactory = E_FAIL;
			if (hModDXGI)
			{
				auto pCreateDXGIFactory1 = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(
					GetProcAddress(hModDXGI, "CreateDXGIFactory1"));
				if (pCreateDXGIFactory1)
					hrFactory = pCreateDXGIFactory1(IID_PPV_ARGS(&pFactory));
			}
			if (SUCCEEDED(hrFactory) && pFactory)
			{
				void** pFactoryVtbl = *reinterpret_cast<void***>(pFactory);
				const auto createSwapChainAddr = reinterpret_cast<size_t>(pFactoryVtbl[DXGIHooking::Factory::CreateSwapChain]);
				const auto createSwapChainForHwndAddr = reinterpret_cast<size_t>(
					pFactoryVtbl[DXGIHooking::Factory::CreateSwapChainForHwnd]);
				pFactory->Release();
				pFactory = nullptr;

				try
				{
					if (!createSwapChain12Hook.is_applied())
					install(createSwapChain12Hook, createSwapChainAddr, [](
					                            IUnknown* pFactoryThis,
					                            IUnknown* pDevice,
					                            DXGI_SWAP_CHAIN_DESC* pDesc,
					                            IDXGISwapChain** ppSwapChain
				                            ) -> HRESULT
					                            {
						                            HookActivityTracker::Guard guard;

						                            const auto ret = createSwapChain12Hook.call_orig(
							                            pFactoryThis, pDevice, pDesc, ppSwapChain);
						                            if (guard.invoke && !g_suppressD3D12QueueCapture
							                            && SUCCEEDED(ret) && ppSwapChain && *ppSwapChain && pDevice)
						                            {
							                            ID3D12CommandQueue* pQueue = nullptr;
							                            if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&pQueue))))
							                            {
								                            RecordD3D12SwapChainQueue(*ppSwapChain, pQueue);
								                            pQueue->Release();
							                            }
						                            }
						                            return ret;
					                            });
				}
				catch (DetourException& ex)
				{
					logger->error("Hooking IDXGIFactory::CreateSwapChain failed: {}", ex.what());
				}

				try
				{
					if (!createSwapChainForHwnd12Hook.is_applied())
					install(createSwapChainForHwnd12Hook, createSwapChainForHwndAddr,
					                                   [](
					                                   IUnknown* pFactoryThis,
					                                   IUnknown* pDevice,
					                                   HWND hWnd,
					                                   const DXGI_SWAP_CHAIN_DESC1* pDesc,
					                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
					                                   IDXGIOutput* pRestrictToOutput,
					                                   IDXGISwapChain1** ppSwapChain
				                                   ) -> HRESULT
					                                   {
						                                   HookActivityTracker::Guard guard;

						                                   const auto ret = createSwapChainForHwnd12Hook.call_orig(
							                                   pFactoryThis, pDevice, hWnd, pDesc, pFullscreenDesc,
							                                   pRestrictToOutput, ppSwapChain);
						                                   if (guard.invoke && !g_suppressD3D12QueueCapture
							                                   && SUCCEEDED(ret) && ppSwapChain && *ppSwapChain
							                                   && pDevice)
						                                   {
							                                   ID3D12CommandQueue* pQueue = nullptr;
							                                   if (SUCCEEDED(
								                                   pDevice->QueryInterface(IID_PPV_ARGS(&pQueue))))
							                                   {
								                                   RecordD3D12SwapChainQueue(*ppSwapChain, pQueue);
								                                   pQueue->Release();
							                                   }
						                                   }
						                                   return ret;
					                                   });
				}
				catch (DetourException& ex)
				{
					logger->error("Hooking IDXGIFactory2::CreateSwapChainForHwnd failed: {}", ex.what());
				}

				logger->info("Hooking IDXGIFactory::CreateSwapChain/CreateSwapChainForHwnd for D3D12 queue capture");
			}
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking D3D12 factory queue capture failed: {}", ex.what());
		}

		if (ownedDxgiModule && !createSwapChain12Hook.is_applied() && !createSwapChainForHwnd12Hook.is_applied())
		{
			FreeLibrary(ownedDxgiModule);
			ownedDxgiModule = nullptr;
		}

		if (!stopping())
		{
			try
			{
				ScopedSuppressD3D12QueueCapture suppressProbeCapture;
				const std::unique_ptr<Direct3D12Hooking::Direct3D12> d3d12(new Direct3D12Hooking::Direct3D12);
				captureDxgiVtable(d3d12->vtable());

				if (void** pQueueVtbl = d3d12->commandQueueVtable())
				{
					constexpr int ExecuteCommandListsIndex = 10;
					d3d12ExecuteCommandListsAddress = reinterpret_cast<size_t>(pQueueVtbl[ExecuteCommandListsIndex]);
				}
			}
			catch (ModuleNotFoundException& ex)
			{
				logger->warn("Module not found: {}", ex.what());
			}
			catch (RuntimeException& ex)
			{
				logger->error("D3D12 runtime error: {}", ex.what());
			}
		}
	}
#endif

#ifndef HYDRAHOOK_NO_D3D11
	if (!stopping() && config.Direct3D.HookDirect3D11 && dxgiPresentAddress == 0)
	{
		try
		{
#ifndef HYDRAHOOK_NO_D3D12
			ScopedSuppressD3D12QueueCapture suppressProbeCapture;
#endif
			const std::unique_ptr<Direct3D11Hooking::Direct3D11> d3d11(new Direct3D11Hooking::Direct3D11);
			captureDxgiVtable(d3d11->vtable());
		}
		catch (ModuleNotFoundException& ex)
		{
			logger->warn("Module not found: {}", ex.what());
		}
		catch (RuntimeException& ex)
		{
			logger->error("D3D11 runtime error: {}", ex.what());
		}
	}
#endif

#ifndef HYDRAHOOK_NO_D3D10
	if (!stopping() && config.Direct3D.HookDirect3D10 && dxgiPresentAddress == 0)
	{
		try
		{
#ifndef HYDRAHOOK_NO_D3D12
			ScopedSuppressD3D12QueueCapture suppressProbeCapture;
#endif
			const std::unique_ptr<Direct3D10Hooking::Direct3D10> d3d10(new Direct3D10Hooking::Direct3D10);
			captureDxgiVtable(d3d10->vtable());
		}
		catch (ModuleNotFoundException& ex)
		{
			logger->warn("Module not found: {}", ex.what());
		}
		catch (RuntimeException& ex)
		{
			logger->error("D3D10 runtime error: {}", ex.what());
		}
	}
#endif

#ifndef HYDRAHOOK_NO_D3D12
	if (!stopping() && config.Direct3D.HookDirect3D12 && d3d12ExecuteCommandListsAddress != 0
		&& !executeCommandLists12Hook.is_applied())
	{
		try
		{
			install(executeCommandLists12Hook, d3d12ExecuteCommandListsAddress, [](
			                                ID3D12CommandQueue* pQueue,
			                                UINT NumCommandLists,
			                                ID3D12CommandList* const* ppCommandLists
		                                ) -> void
			                                {
				                                HookActivityTracker::Guard guard;

				                                if (guard.invoke && pQueue && !g_suppressD3D12QueueCapture
					                                && pQueue != g_lastObservedDirectQueue.load(std::memory_order_acquire)
					                                && pQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
				                                {
					                                ID3D12Device* pDevice = nullptr;
					                                if (SUCCEEDED(pQueue->GetDevice(IID_PPV_ARGS(&pDevice))) &&
						                                pDevice)
					                                {
						                                ID3D12CommandQueue* displaced = nullptr;
						                                {
							                                SrwExclusiveLock lock(&g_d3d12QueueMapLock);
							                                auto it = g_d3d12DeviceToQueue.find(pDevice);
							                                if (it == g_d3d12DeviceToQueue.end() || it->second != pQueue)
							                                {
								                                if (it != g_d3d12DeviceToQueue.end() && it->second)
									                                displaced = it->second;
								                                pQueue->AddRef();
								                                g_d3d12DeviceToQueue[pDevice] = pQueue;
							                                }
							                                g_lastObservedDirectQueue.store(pQueue, std::memory_order_release);
						                                }
						                                pDevice->Release();
						                                if (displaced)
							                                displaced->Release();
					                                }
				                                }
				                                executeCommandLists12Hook.call_orig(
					                                pQueue, NumCommandLists, ppCommandLists);
			                                });
			logger->info("Hooking ID3D12CommandQueue::ExecuteCommandLists for runtime queue capture");
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking ID3D12CommandQueue::ExecuteCommandLists failed: {}", ex.what());
		}
	}
#endif

	// Factory capture is active before the optional read starts. Present
	// uses recorded and built-in associations while that read is pending.
#if defined(_M_X64) && !defined(_M_ARM64EC) && !defined(HYDRAHOOK_NO_D3D12)
	if (!stopping())
		StartDxgiCatalogRead(config.Direct3D.HookDirect3D12 != FALSE);
#endif

	// D3D10, D3D11, and D3D12 share the same DXGI CDXGISwapChain implementation.
	// Install at most one Detours hook per vtable slot with isolated error boundaries
	// and dispatch by swap chain device; stacking multiple Detours hooks on the same
	// target corrupts the prologue if detached out of order.
	if (dxgiPresentAddress != 0 && !swapChainPresentHook.is_applied())
	{
		try
		{
			logger->info("Hooking IDXGISwapChain::Present");

			install(swapChainPresentHook, dxgiPresentAddress, [](
			                           IDXGISwapChain* chain,
			                           UINT SyncInterval,
			                           UINT Flags
		                           ) -> HRESULT
			                           {
				                           HookActivityTracker::Guard guard;

				                           if (!guard.invoke)
					                           return swapChainPresentHook.call_orig(chain, SyncInterval, Flags);

				                           const auto runtime = DetectDxgiRuntime(chain);

#ifndef HYDRAHOOK_NO_D3D12
				                           if (runtime == DxgiRuntime::D3D12)
							{
							{

						                           g_announce.present12.call([&pChain = chain]()
						                           {
							                           if (g_logD3D12) g_logD3D12->info(
								                           "++ IDXGISwapChain::Present called");

							                           StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                           INVOKE_HYDRAHOOK_GAME_HOOKED(engine, HydraHookDirect3DVersion12);
						                           });

						                           HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                           HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                           &pre, engine, engine->CustomContext);

						                           INVOKE_D3D12_CALLBACK(engine, EvtHydraHookD3D12PrePresent, chain,
						                                                 SyncInterval, Flags, &pre);

						                           const auto ret = swapChainPresentHook.call_orig(
							                           chain, SyncInterval, Flags);

						                           HYDRAHOOK_EVT_POST_EXTENSION post;
						                           HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                           &post, engine, engine->CustomContext);

						                           INVOKE_D3D12_CALLBACK(engine, EvtHydraHookD3D12PostPresent, chain,
						                                                 SyncInterval, Flags, &post);

						                           return ret;
					                           }
				                           }
#endif

#ifndef HYDRAHOOK_NO_D3D11
				                           if (runtime == DxgiRuntime::D3D11)
							{
							{

						                           g_announce.present11.call([&pChain = chain]()
						                           {
							                           if (g_logD3D11) g_logD3D11->info(
								                           "++ IDXGISwapChain::Present called");

							                           StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                           INVOKE_HYDRAHOOK_GAME_HOOKED(engine, HydraHookDirect3DVersion11);
						                           });

						                           HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                           HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                           &pre, engine, engine->CustomContext);

						                           INVOKE_D3D11_CALLBACK(
							                           engine,
							                           EvtHydraHookD3D11PrePresent,
							                           chain,
							                           SyncInterval,
							                           Flags,
							                           &pre
						                           );

						                           const auto ret = swapChainPresentHook.call_orig(
							                           chain, SyncInterval, Flags);

						                           HYDRAHOOK_EVT_POST_EXTENSION post;
						                           HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                           &post, engine, engine->CustomContext);

						                           INVOKE_D3D11_CALLBACK(
							                           engine,
							                           EvtHydraHookD3D11PostPresent,
							                           chain,
							                           SyncInterval,
							                           Flags,
							                           &post
						                           );

						                           return ret;
					                           }
				                           }
#endif

#ifndef HYDRAHOOK_NO_D3D10
				                           if (runtime == DxgiRuntime::D3D10)
							{
							{

						                           // Keep the lookup current if the game swaps its swap chain.
						                           StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, chain);
						                           g_announce.present10.call([&pChain = chain]()
						                           {
							                           if (g_logD3D10) g_logD3D10->info(
								                           "++ IDXGISwapChain::Present called");

							                           StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                           INVOKE_HYDRAHOOK_GAME_HOOKED(engine, HydraHookDirect3DVersion10);
						                           });

						                           INVOKE_D3D10_CALLBACK(engine, EvtHydraHookD3D10PrePresent, chain,
						                                                 SyncInterval, Flags);

						                           const auto ret = swapChainPresentHook.call_orig(
							                           chain, SyncInterval, Flags);

						                           INVOKE_D3D10_CALLBACK(engine, EvtHydraHookD3D10PostPresent, chain,
						                                                 SyncInterval, Flags);

						                           return ret;
					                           }
				                           }
#endif

				                           return swapChainPresentHook.call_orig(chain, SyncInterval, Flags);
			                           });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking IDXGISwapChain::Present failed: {}", ex.what());
		}
	}

	if (dxgiResizeTargetAddress != 0 && !swapChainResizeTargetHook.is_applied())
	{
		try
		{
			logger->info("Hooking IDXGISwapChain::ResizeTarget");

			install(swapChainResizeTargetHook, dxgiResizeTargetAddress, [](
			                                IDXGISwapChain* chain,
			                                const DXGI_MODE_DESC* pNewTargetParameters
		                                ) -> HRESULT
			                                {
				                                HookActivityTracker::Guard guard;

				                                if (!guard.invoke)
					                                return swapChainResizeTargetHook.call_orig(
						                                chain, pNewTargetParameters);

#ifndef HYDRAHOOK_NO_D3D12
				                                if (DispatchSwapChainDevice<ID3D12Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D12))
							{
							{

						                                g_announce.resizeTarget12.call([]()
						                                {
							                                if (g_logD3D12) g_logD3D12->info(
								                                "++ IDXGISwapChain::ResizeTarget called");
						                                });

						                                HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                                HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                &pre, engine, engine->CustomContext);

						                                INVOKE_D3D12_CALLBACK(
							                                engine, EvtHydraHookD3D12PreResizeTarget, chain,
							                                pNewTargetParameters, &pre);

						                                const auto ret = swapChainResizeTargetHook.call_orig(
							                                chain, pNewTargetParameters);

						                                HYDRAHOOK_EVT_POST_EXTENSION post;
						                                HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                &post, engine, engine->CustomContext);

						                                INVOKE_D3D12_CALLBACK(
							                                engine, EvtHydraHookD3D12PostResizeTarget, chain,
							                                pNewTargetParameters, &post);

						                                return ret;
					                                }
				                                }
#endif

#ifndef HYDRAHOOK_NO_D3D11
				                                if (DispatchSwapChainDevice<ID3D11Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D11))
							{
							{

						                                g_announce.resizeTarget11.call([]()
						                                {
							                                if (g_logD3D11) g_logD3D11->info(
								                                "++ IDXGISwapChain::ResizeTarget called");
						                                });

						                                HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                                HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                &pre, engine, engine->CustomContext);

						                                INVOKE_D3D11_CALLBACK(
							                                engine,
							                                EvtHydraHookD3D11PreResizeTarget,
							                                chain,
							                                pNewTargetParameters,
							                                &pre
						                                );

						                                const auto ret = swapChainResizeTargetHook.call_orig(
							                                chain, pNewTargetParameters);

						                                HYDRAHOOK_EVT_POST_EXTENSION post;
						                                HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                &post, engine, engine->CustomContext);

						                                INVOKE_D3D11_CALLBACK(
							                                engine,
							                                EvtHydraHookD3D11PostResizeTarget,
							                                chain,
							                                pNewTargetParameters,
							                                &post
						                                );

						                                return ret;
					                                }
				                                }
#endif

#ifndef HYDRAHOOK_NO_D3D10
				                                if (DispatchSwapChainDevice<ID3D10Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D10))
							{
							{

						                                g_announce.resizeTarget10.call([]()
						                                {
							                                if (g_logD3D10) g_logD3D10->info(
								                                "++ IDXGISwapChain::ResizeTarget called");
						                                });

						                                INVOKE_D3D10_CALLBACK(
							                                engine, EvtHydraHookD3D10PreResizeTarget, chain,
							                                pNewTargetParameters);

						                                const auto ret = swapChainResizeTargetHook.call_orig(
							                                chain, pNewTargetParameters);

						                                INVOKE_D3D10_CALLBACK(
							                                engine, EvtHydraHookD3D10PostResizeTarget, chain,
							                                pNewTargetParameters);

						                                return ret;
					                                }
				                                }
#endif

				                                return swapChainResizeTargetHook.call_orig(chain, pNewTargetParameters);
			                                });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking IDXGISwapChain::ResizeTarget failed: {}", ex.what());
		}
	}

	if (dxgiResizeBuffersAddress != 0 && !swapChainResizeBuffersHook.is_applied())
	{
		try
		{
			logger->info("Hooking IDXGISwapChain::ResizeBuffers");

			install(swapChainResizeBuffersHook, dxgiResizeBuffersAddress, [](
			                                 IDXGISwapChain* chain,
			                                 UINT BufferCount,
			                                 UINT Width,
			                                 UINT Height,
			                                 DXGI_FORMAT NewFormat,
			                                 UINT SwapChainFlags
		                                 ) -> HRESULT
			                                 {
				                                 HookActivityTracker::Guard guard;

				                                 if (!guard.invoke)
					                                 return swapChainResizeBuffersHook.call_orig(
						                                 chain, BufferCount, Width, Height, NewFormat, SwapChainFlags);

#ifndef HYDRAHOOK_NO_D3D12
				                                 if (DispatchSwapChainDevice<ID3D12Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D12))
							{
							{

						                                 g_announce.resizeBuffers12.call([]()
						                                 {
							                                 if (g_logD3D12) g_logD3D12->info(
								                                 "++ IDXGISwapChain::ResizeBuffers called");
						                                 });

						                                 D3D12ResizePreExtension pre;
						                                 HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                 &pre, engine, engine->CustomContext);

						                                 {
						                                     D3D12ResizeCallbackScope callback(pre);
						                                     INVOKE_D3D12_CALLBACK(
						                                         engine, EvtHydraHookD3D12PreResizeBuffers, chain,
						                                         BufferCount, Width, Height, NewFormat, SwapChainFlags,
						                                         &pre);
						                                 }

						                                 if (pre.Deferred)
						                                     return DXGI_ERROR_WAS_STILL_DRAWING;

						                                 const auto ret = swapChainResizeBuffersHook.call_orig(
							                                 chain, BufferCount, Width, Height, NewFormat,
							                                 SwapChainFlags);

						                                 HYDRAHOOK_EVT_POST_EXTENSION post;
						                                 HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                 &post, engine, engine->CustomContext);

						                                 INVOKE_D3D12_CALLBACK(
							                                 engine, EvtHydraHookD3D12PostResizeBuffers, chain,
							                                 BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                 &post);

						                                 return ret;
					                                 }
				                                 }
#endif

#ifndef HYDRAHOOK_NO_D3D11
				                                 if (DispatchSwapChainDevice<ID3D11Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D11))
							{
							{

						                                 g_announce.resizeBuffers11.call([]()
						                                 {
							                                 if (g_logD3D11) g_logD3D11->info(
								                                 "++ IDXGISwapChain::ResizeBuffers called");
						                                 });

						                                 HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                                 HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                 &pre, engine, engine->CustomContext);

						                                 INVOKE_D3D11_CALLBACK(
							                                 engine, EvtHydraHookD3D11PreResizeBuffers, chain,
							                                 BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                 &pre);

						                                 const auto ret = swapChainResizeBuffersHook.call_orig(
							                                 chain, BufferCount, Width, Height, NewFormat,
							                                 SwapChainFlags);

						                                 HYDRAHOOK_EVT_POST_EXTENSION post;
						                                 HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                 &post, engine, engine->CustomContext);

						                                 INVOKE_D3D11_CALLBACK(
							                                 engine, EvtHydraHookD3D11PostResizeBuffers, chain,
							                                 BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                 &post);

						                                 return ret;
					                                 }
				                                 }
#endif

#ifndef HYDRAHOOK_NO_D3D10
				                                 if (DispatchSwapChainDevice<ID3D10Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D10))
							{
							{

						                                 g_announce.resizeBuffers10.call([]()
						                                 {
							                                 if (g_logD3D10) g_logD3D10->info(
								                                 "++ IDXGISwapChain::ResizeBuffers called");
						                                 });

						                                 INVOKE_D3D10_CALLBACK(
							                                 engine, EvtHydraHookD3D10PreResizeBuffers, chain,
							                                 BufferCount, Width, Height, NewFormat, SwapChainFlags);

						                                 const auto ret = swapChainResizeBuffersHook.call_orig(
							                                 chain, BufferCount, Width, Height, NewFormat,
							                                 SwapChainFlags);

						                                 INVOKE_D3D10_CALLBACK(
							                                 engine, EvtHydraHookD3D10PostResizeBuffers, chain,
							                                 BufferCount, Width, Height, NewFormat, SwapChainFlags);

						                                 return ret;
					                                 }
				                                 }
#endif

				                                 return swapChainResizeBuffersHook.call_orig(
					                                 chain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
			                                 });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking IDXGISwapChain::ResizeBuffers failed: {}", ex.what());
		}
	}

	if (dxgiPresent1Address != 0 && !swapChainPresent1Hook.is_applied())
	{
		try
		{
			logger->info("Hooking IDXGISwapChain1::Present1");

			install(swapChainPresent1Hook, dxgiPresent1Address, [](
			                            IDXGISwapChain1* chain,
			                            UINT SyncInterval,
			                            UINT PresentFlags,
			                            const DXGI_PRESENT_PARAMETERS* pPresentParameters
		                            ) -> HRESULT
			                            {
				                            HookActivityTracker::Guard guard;

				                            if (!guard.invoke)
					                            return swapChainPresent1Hook.call_orig(
						                            chain, SyncInterval, PresentFlags, pPresentParameters);

				                            const auto runtime = DetectDxgiRuntime(chain);

#ifndef HYDRAHOOK_NO_D3D12
				                            if (runtime == DxgiRuntime::D3D12)
							{
							{

						                            g_announce.present12.call([&pChain = chain]()
						                            {
							                            if (g_logD3D12) g_logD3D12->info(
								                            "++ IDXGISwapChain1::Present1 called (D3D12)");

							                            StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                            INVOKE_HYDRAHOOK_GAME_HOOKED(
								                            engine, HydraHookDirect3DVersion12);
						                            });

						                            HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                            HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                            &pre, engine, engine->CustomContext);

						                            INVOKE_D3D12_CALLBACK(
							                            engine, EvtHydraHookD3D12PrePresent, chain, SyncInterval,
							                            PresentFlags, &pre);

						                            const auto ret = swapChainPresent1Hook.call_orig(
							                            chain, SyncInterval, PresentFlags, pPresentParameters);

						                            HYDRAHOOK_EVT_POST_EXTENSION post;
						                            HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                            &post, engine, engine->CustomContext);

						                            INVOKE_D3D12_CALLBACK(
							                            engine, EvtHydraHookD3D12PostPresent, chain, SyncInterval,
							                            PresentFlags, &post);

						                            return ret;
					                            }
				                            }
#endif

#ifndef HYDRAHOOK_NO_D3D11
				                            if (runtime == DxgiRuntime::D3D11)
							{
							{

						                            g_announce.present11.call([&pChain = chain]()
						                            {
							                            if (g_logD3D11) g_logD3D11->info(
								                            "++ IDXGISwapChain1::Present1 called (D3D11)");

							                            StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                            INVOKE_HYDRAHOOK_GAME_HOOKED(
								                            engine, HydraHookDirect3DVersion11);
						                            });

						                            HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                            HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                            &pre, engine, engine->CustomContext);

						                            INVOKE_D3D11_CALLBACK(
							                            engine, EvtHydraHookD3D11PrePresent, chain, SyncInterval,
							                            PresentFlags, &pre);

						                            const auto ret = swapChainPresent1Hook.call_orig(
							                            chain, SyncInterval, PresentFlags, pPresentParameters);

						                            HYDRAHOOK_EVT_POST_EXTENSION post;
						                            HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                            &post, engine, engine->CustomContext);

						                            INVOKE_D3D11_CALLBACK(
							                            engine, EvtHydraHookD3D11PostPresent, chain, SyncInterval,
							                            PresentFlags, &post);

						                            return ret;
					                            }
				                            }
#endif

#ifndef HYDRAHOOK_NO_D3D10
				                            if (runtime == DxgiRuntime::D3D10)
							{
							{

						                            // Keep the lookup current if the game swaps its swap chain.
						                            StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, chain);
						                            g_announce.present10.call([&pChain = chain]()
						                            {
							                            if (g_logD3D10) g_logD3D10->info(
								                            "++ IDXGISwapChain1::Present1 called (D3D10)");

							                            StoreRenderPipelinePtr(engine->RenderPipeline.pSwapChain, pChain);

							                            INVOKE_HYDRAHOOK_GAME_HOOKED(
								                            engine, HydraHookDirect3DVersion10);
						                            });

						                            INVOKE_D3D10_CALLBACK(
							                            engine, EvtHydraHookD3D10PrePresent, chain, SyncInterval,
							                            PresentFlags);

						                            const auto ret = swapChainPresent1Hook.call_orig(
							                            chain, SyncInterval, PresentFlags, pPresentParameters);

						                            INVOKE_D3D10_CALLBACK(
							                            engine, EvtHydraHookD3D10PostPresent, chain, SyncInterval,
							                            PresentFlags);

						                            return ret;
					                            }
				                            }
#endif

				                            return swapChainPresent1Hook.call_orig(
					                            chain, SyncInterval, PresentFlags, pPresentParameters);
			                            });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking IDXGISwapChain1::Present1 failed: {}", ex.what());
		}
	}

	if (dxgiResizeBuffers1Address != 0 && !swapChainResizeBuffers1Hook.is_applied())
	{
		try
		{
			logger->info("Hooking IDXGISwapChain3::ResizeBuffers1");

			install(swapChainResizeBuffers1Hook, dxgiResizeBuffers1Address, [](
			                                  IDXGISwapChain3* chain,
			                                  UINT BufferCount,
			                                  UINT Width,
			                                  UINT Height,
			                                  DXGI_FORMAT NewFormat,
			                                  UINT SwapChainFlags,
			                                  const UINT* pCreationNodeMask,
			                                  IUnknown* const* ppPresentQueue
		                                  ) -> HRESULT
			                                  {
				                                  HookActivityTracker::Guard guard;

				                                  if (!guard.invoke)
					                                  return swapChainResizeBuffers1Hook.call_orig(
						                                  chain, BufferCount, Width, Height, NewFormat, SwapChainFlags,
						                                  pCreationNodeMask, ppPresentQueue);

#ifndef HYDRAHOOK_NO_D3D12
				                                  if (DispatchSwapChainDevice<ID3D12Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D12))
							{
							{

						                                  g_announce.resizeBuffers1D3D12.call([]()
						                                  {
							                                  if (g_logD3D12) g_logD3D12->info(
								                                  "++ IDXGISwapChain3::ResizeBuffers1 called (D3D12)");
						                                  });

						                                  D3D12ResizePreExtension pre;
						                                  HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                  &pre, engine, engine->CustomContext);

						                                  {
						                                      D3D12ResizeCallbackScope callback(pre);
						                                      INVOKE_D3D12_CALLBACK(
						                                          engine, EvtHydraHookD3D12PreResizeBuffers, chain,
						                                          BufferCount, Width, Height, NewFormat, SwapChainFlags,
						                                          &pre);
						                                  }

						                                  if (pre.Deferred)
						                                      return DXGI_ERROR_WAS_STILL_DRAWING;

						                                  const auto ret = swapChainResizeBuffers1Hook.call_orig(
							                                  chain, BufferCount, Width, Height, NewFormat,
							                                  SwapChainFlags, pCreationNodeMask, ppPresentQueue);

						                                  if (SUCCEEDED(ret))
						                                  {
						                                      DXGI_SWAP_CHAIN_DESC1 desc{};
						                                      const auto count = BufferCount ? BufferCount :
						                                          (SUCCEEDED(chain->GetDesc1(&desc)) ? desc.BufferCount : 0);
						                                      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
						                                      queue.Attach(GetUniformD3D12PresentQueue(count, ppPresentQueue));
						                                      RecordD3D12SwapChainQueue(chain, queue.Get());
						                                  }
						                                  HYDRAHOOK_EVT_POST_EXTENSION post;
						                                  HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                  &post, engine, engine->CustomContext);

						                                  INVOKE_D3D12_CALLBACK(
							                                  engine, EvtHydraHookD3D12PostResizeBuffers, chain,
							                                  BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                  &post);

						                                  return ret;
					                                  }
				                                  }
#endif

#ifndef HYDRAHOOK_NO_D3D11
				                                  if (DispatchSwapChainDevice<ID3D11Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D11))
							{
							{

						                                  g_announce.resizeBuffers1D3D11.call([]()
						                                  {
							                                  if (g_logD3D11) g_logD3D11->info(
								                                  "++ IDXGISwapChain3::ResizeBuffers1 called (D3D11)");
						                                  });

						                                  HYDRAHOOK_EVT_PRE_EXTENSION pre;
						                                  HYDRAHOOK_EVT_PRE_EXTENSION_INIT(
							                                  &pre, engine, engine->CustomContext);

						                                  INVOKE_D3D11_CALLBACK(
							                                  engine, EvtHydraHookD3D11PreResizeBuffers, chain,
							                                  BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                  &pre);

						                                  const auto ret = swapChainResizeBuffers1Hook.call_orig(
							                                  chain, BufferCount, Width, Height, NewFormat,
							                                  SwapChainFlags, pCreationNodeMask, ppPresentQueue);

						                                  HYDRAHOOK_EVT_POST_EXTENSION post;
						                                  HYDRAHOOK_EVT_POST_EXTENSION_INIT(
							                                  &post, engine, engine->CustomContext);

						                                  INVOKE_D3D11_CALLBACK(
							                                  engine, EvtHydraHookD3D11PostResizeBuffers, chain,
							                                  BufferCount, Width, Height, NewFormat, SwapChainFlags,
							                                  &post);

						                                  return ret;
					                                  }
				                                  }
#endif

#ifndef HYDRAHOOK_NO_D3D10
				                                  if (DispatchSwapChainDevice<ID3D10Device>(chain, engine->EngineConfig.Direct3D.HookDirect3D10))
							{
							{

						                                  g_announce.resizeBuffers1D3D10.call([]()
						                                  {
							                                  if (g_logD3D10) g_logD3D10->info(
								                                  "++ IDXGISwapChain3::ResizeBuffers1 called (D3D10)");
						                                  });

						                                  INVOKE_D3D10_CALLBACK(
							                                  engine, EvtHydraHookD3D10PreResizeBuffers, chain,
							                                  BufferCount, Width, Height, NewFormat, SwapChainFlags);

						                                  const auto ret = swapChainResizeBuffers1Hook.call_orig(
							                                  chain, BufferCount, Width, Height, NewFormat,
							                                  SwapChainFlags, pCreationNodeMask, ppPresentQueue);

						                                  INVOKE_D3D10_CALLBACK(
							                                  engine, EvtHydraHookD3D10PostResizeBuffers, chain,
							                                  BufferCount, Width, Height, NewFormat, SwapChainFlags);

						                                  return ret;
					                                  }
				                                  }
#endif

				                                  return swapChainResizeBuffers1Hook.call_orig(
					                                  chain, BufferCount, Width, Height, NewFormat, SwapChainFlags,
					                                  pCreationNodeMask, ppPresentQueue);
			                                  });
		}
		catch (DetourException& ex)
		{
			logger->error("Hooking IDXGISwapChain3::ResizeBuffers1 failed: {}", ex.what());
		}
	}

#pragma endregion

#pragma region Core Audio

#ifndef HYDRAHOOK_NO_COREAUDIO

	if (!stopping() && config.CoreAudio.HookCoreAudio)
	{
		try
		{
			CoreAudioHooking::ProbeScope suppress;
			const CoreAudioHooking::AudioRenderClientHook arc;
			const auto known = CoreAudioHooking::IdentifyAudioSes(arc.getBuffer, arc.releaseBuffer);
			CoreAudioHooking::ResetFormats(arc.mix, known);
#if defined(_M_X64) && !defined(_M_ARM64EC)
			if (!known)
			{
				const auto launch = CoreAudioHooking::RequestCatalog(arc.getBuffer, arc.releaseBuffer);
				if (launch && !StartCatalogReader(ReadAudioCatalogOnWorker))
					CoreAudioHooking::CatalogStartFailed(*launch);
			}
#endif
			// Existing consumers must still receive packets if optional format
			// tracking fails. Install GetService last so partial tracking can
			// never publish an exact render format.
			logger->info("Hooking Core Audio render buffers");
			install(arcGetBufferHook, arc.getBuffer, [](IAudioRenderClient* client, UINT32 frames, BYTE** data)
			{
				return DispatchArcBuffer<true>(arcGetBufferHook, &HYDRAHOOK_ARC_EVENT_CALLBACKS::EvtHydraHookARCPreGetBuffer,
					&HYDRAHOOK_ARC_EVENT_CALLBACKS::EvtHydraHookARCPostGetBuffer, client, frames, data);
			});
			install(arcReleaseBufferHook, arc.releaseBuffer, [](IAudioRenderClient* client, UINT32 frames, DWORD flags)
			{
				return DispatchArcBuffer<false>(arcReleaseBufferHook, &HYDRAHOOK_ARC_EVENT_CALLBACKS::EvtHydraHookARCPreReleaseBuffer,
					&HYDRAHOOK_ARC_EVENT_CALLBACKS::EvtHydraHookARCPostReleaseBuffer, client, frames, flags);
			});
			logger->info("Hooking Core Audio stream initialization");
			const auto sharedTarget = arc.sharedInitializeTarget();
			install(arcInitializeHook, arc.initialize, [](IAudioClient* client, AUDCLNT_SHAREMODE mode, DWORD flags,
				REFERENCE_TIME duration, REFERENCE_TIME period, const WAVEFORMATEX* wave, LPCGUID session)
			{
				HookActivityTracker::Guard guard;
				const auto hr = arcInitializeHook.call_orig(client, mode, flags, duration, period, wave, session);
				if (guard.invoke && !CoreAudioHooking::probing && SUCCEEDED(hr))
					CoreAudioHooking::RecordInitialization(ArcIdentity(client).Get(), wave, mode, flags);
				return hr;
			});
			if (sharedTarget)
			{
				install(arcSharedHook, sharedTarget, [](IAudioClient3* client, DWORD flags, UINT32 period,
					const WAVEFORMATEX* wave, LPCGUID session)
				{
					HookActivityTracker::Guard guard;
					const auto hr = arcSharedHook.call_orig(client, flags, period, wave, session);
					if (guard.invoke && !CoreAudioHooking::probing && SUCCEEDED(hr))
						CoreAudioHooking::RecordInitialization(ArcIdentity(client).Get(), wave, AUDCLNT_SHAREMODE_SHARED, flags);
					return hr;
				});
			}
			install(arcServiceHook, arc.getService, [](IAudioClient* client, REFIID iid, void** service)
			{
				HookActivityTracker::Guard guard;
				const auto hr = arcServiceHook.call_orig(client, iid, service);
				if (guard.invoke && !CoreAudioHooking::probing && SUCCEEDED(hr) &&
				    iid == __uuidof(IAudioRenderClient) && service && *service)
					CoreAudioHooking::RecordService(ArcIdentity(client).Get(), static_cast<IAudioRenderClient*>(*service));
				return hr;
			});
		}
		catch (DetourException& ex)
		{
			if (arcReleaseBufferHook.is_applied())
				logger->warn("Core Audio format tracking unavailable; buffer callbacks remain active: {}", ex.what());
			else
				logger->error("Hooking Core Audio render buffers failed: {}", ex.what());
		}
		catch (ARCException& ex)
		{
			logger->error("Initializing Core Audio (ARC) failed: {} (HRESULT {})",
			              ex.what(), ex.hresult());
		}
		catch (RuntimeException& ex)
		{
			logger->error("Core Audio (ARC) runtime error: {}", ex.what());
		}
	}

#endif

#pragma endregion

	if (!stopping())
	{
		logger->info("Library initialized successfully");
		HydraHookIpcPublishRunning(engine);
	}

	//
	// Wait until cancellation requested
	// 
	const auto result = WaitForSingleObject(engine->EngineCancellationEvent, INFINITE);
	if (result == WAIT_FAILED)
		logger->error("Shutting down hooks... wait failed: {}", GetLastError());
	else
		logger->info("Shutting down hooks... (result: {})", result);
	switch (result)
	{
	case WAIT_ABANDONED:
		logger->info("Shutting down hooks... Unknown state, host process might crash");
		break;
	case WAIT_OBJECT_0:
		logger->info("Shutting down hooks... Thread shutdown complete");
		break;
	case WAIT_FAILED:
		logger->info("Shutting down hooks... Unknown error, host process might crash");
		break;
	default:
		logger->info("Shutting down hooks... Unexpected return value, terminating");
		break;
	}
	//
	// Signal shutdown: new hook invocations will skip callbacks
	//
	HookActivityTracker::shutdown();
	logger->info("Shutdown flag set, new hook invocations will skip callbacks");

	//
	// Notify host that we are about to release all render pipeline hooks
	// 
	if (engine->EngineConfig.EvtHydraHookGamePreUnhook)
	{
		engine->EngineConfig.EvtHydraHookGamePreUnhook(engine);
	}

	//
	// Remove all hooks -- after this no new threads can enter any lambda
	//
	bool allRemoved = true;
	const auto rm = [&allRemoved](auto& hook)
	{
		if (!hook.remove_nothrow())
			allRemoved = false;
	};
	{
		// Detach in reverse (LIFO) installation order as defense-in-depth so any
		// stacked Detours trampolines unwind cleanly.
#ifndef HYDRAHOOK_NO_COREAUDIO
		rm(arcServiceHook);
		rm(arcSharedHook);
		rm(arcInitializeHook);
		rm(arcReleaseBufferHook);
		rm(arcGetBufferHook);
#endif

		rm(swapChainResizeBuffers1Hook);
		rm(swapChainPresent1Hook);
		rm(swapChainResizeBuffersHook);
		rm(swapChainResizeTargetHook);
		rm(swapChainPresentHook);

#ifndef HYDRAHOOK_NO_D3D12
		rm(executeCommandLists12Hook);
		rm(createSwapChainForHwnd12Hook);
		rm(createSwapChain12Hook);
		D3D12_ReleaseQueueMaps();
#endif

#ifndef HYDRAHOOK_NO_D3D9
		rm(reset9ExHook);
		rm(present9ExHook);
		rm(endScene9Hook);
		rm(reset9Hook);
		rm(present9Hook);
#endif
	}

	//
	// A manual unhook keeps the DLL loaded, so the flow-control hooks must go too
	//
	if (engine->SkipDllUnloadOnExit.load(std::memory_order_acquire)
		&& !engine->FreeLibraryHookActive.load(std::memory_order_acquire))
	{
		rm(g_exitProcessHook);
		rm(g_postQuitMessageHook);
		rm(g_freeLibraryHook);
	}

	if (allRemoved)
		logger->info("Hooks disabled");
	else
		logger->error("Unhooking failed for at least one hook");

	//
	// Wait for all in-flight hook lambdas to finish before touching
	// callback tables or unloading the DLL
	//
	if (!HookActivityTracker::drain())
	{
		logger->error("Timed out waiting for in-flight callbacks to drain");
		engine->DrainIncomplete.store(true, std::memory_order_release);
	}
	else
	{
		logger->info("All in-flight hook callbacks drained");
		engine->DrainIncomplete.store(false, std::memory_order_release);
		ClearChannelLoggers();

		ZeroMemory(&engine->EventsD3D9, sizeof(engine->EventsD3D9));
		ZeroMemory(&engine->EventsD3D10, sizeof(engine->EventsD3D10));
		ZeroMemory(&engine->EventsD3D11, sizeof(engine->EventsD3D11));
		ZeroMemory(&engine->EventsD3D12, sizeof(engine->EventsD3D12));
		{
			SrwExclusiveLock lock(&engine->ArcCallbackLock);
			engine->EventsARC = {};
		}
		CoreAudioHooking::ResetFormats();

#ifndef HYDRAHOOK_NO_D3D12
		if (ownedDxgiModule && allRemoved)
		{
			FreeLibrary(ownedDxgiModule);
			ownedDxgiModule = nullptr;
		}
#endif
	}

	//
	// Notify host that we released all render pipeline hooks
	// 
	if (engine->EngineConfig.EvtHydraHookGamePostUnhook)
	{
		engine->EngineConfig.EvtHydraHookGamePostUnhook(engine);
	}

	logger->info("Exiting worker thread");

	const std::uint32_t ipcOrigin = engine->LastShutdownOrigin.load(std::memory_order_acquire);
	std::uint32_t ipcFlags = 0;
	if (engine->DrainIncomplete.load(std::memory_order_acquire))
		ipcFlags |= HydraHookIpcFlagDrainIncomplete;
	const bool manualUnhook = ipcOrigin == HydraHookIpcShutdownOriginManualUnhook;
	const bool postQuit = ipcOrigin == HydraHookIpcShutdownOriginPostQuitMessage;
	const bool rehookAllowed = !engine->RehookDisabled.load(std::memory_order_acquire)
		&& engine->RehookWait != nullptr
		&& (manualUnhook || (postQuit && g_freeLibraryHook.is_applied()));
	if (rehookAllowed)
		ipcFlags |= HydraHookIpcFlagRehookSupported;
	if ((ipcFlags & HydraHookIpcFlagRehookSupported) != 0)
		HydraHookIpcArmRehookWait(engine);
	HydraHookIpcPublish(engine, HydraHookIpcStateStopped, ipcOrigin,
	                    static_cast<std::uint32_t>(engine->GameVersion.load(std::memory_order_acquire)),
	                    ipcFlags);

	HydraHookLoggingDisableAsync();

	// A thread quit does not release the host's LoadLibrary reference. Keep
	// it across rehooks and let the host's explicit FreeLibrary balance it.
	if (postQuit || engine->FreeLibraryHookActive.load(std::memory_order_acquire)
		|| engine->SkipDllUnloadOnExit.load(std::memory_order_acquire))
	{
		ExitThread(0);
	}
	else
	{
		FreeLibraryAndExitThread(engine->HostInstance, 0);
	}
}

ID3D12CommandQueue* GetUniformD3D12PresentQueue(UINT bufferCount, IUnknown* const* presentQueues)
{
	if (!bufferCount || !presentQueues || !presentQueues[0])
		return nullptr;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
	Microsoft::WRL::ComPtr<IUnknown> identity;
	if (FAILED(presentQueues[0]->QueryInterface(IID_PPV_ARGS(&queue))) ||
		queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || FAILED(queue.As(&identity)))
		return nullptr;
	for (UINT i = 1; i < bufferCount; ++i)
	{
		Microsoft::WRL::ComPtr<IUnknown> other;
		if (!presentQueues[i] || FAILED(presentQueues[i]->QueryInterface(IID_PPV_ARGS(&other))) || other.Get() != identity.Get())
			return nullptr;
	}
	return queue.Detach();
}

#if defined(_M_X64) && !defined(_M_ARM64EC) && !defined(HYDRAHOOK_NO_D3D12)
static const BYTE* GetVerifiedDXGIGetterAddress() noexcept
{
	const auto status = static_cast<DxgiModuleStatus>(g_dxgiModuleStatus.load(std::memory_order_acquire));
	if (status == DxgiModuleStatus::Supported)
		return g_dxgiGetterAddress.load(std::memory_order_acquire);
	if (status == DxgiModuleStatus::Unsupported)
		return nullptr;

	constexpr hydrahook::dxgi::CatalogEntry builds[] = {
		// 26100.9818, dxgi.pdb 5772469f-b293-d6ca-f3c5-c6e237984b9f, age 1.
		{{'R', 'S', 'D', 'S', 0x9f, 0x46, 0x72, 0x57, 0x93, 0xb2, 0xca, 0xd6,
			0xf3, 0xc5, 0xc6, 0xe2, 0x37, 0x98, 0x4b, 0x9f, 1, 0, 0, 0}, 0x6f40},
		// 26100.10248, dxgi.pdb 98cf69c5-3a97-cb57-fc21-2a1933e6c4d7, age 1.
		{{'R', 'S', 'D', 'S', 0xc5, 0x69, 0xcf, 0x98, 0x97, 0x3a, 0x57, 0xcb,
			0xfc, 0x21, 0x2a, 0x19, 0x33, 0xe6, 0xc4, 0xd7, 1, 0, 0, 0}, 0x6c70}
	};
	const auto* image = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"dxgi.dll"));
	if (!image)
		return nullptr;

	SrwSharedLock lock(&g_dxgiCatalogLock);
	const auto current = static_cast<DxgiModuleStatus>(g_dxgiModuleStatus.load(std::memory_order_acquire));
	if (current == DxgiModuleStatus::Supported)
		return g_dxgiGetterAddress.load(std::memory_order_acquire);
	if (current == DxgiModuleStatus::Unsupported)
		return nullptr;
	const auto* getter = current == DxgiModuleStatus::WaitingForCatalog ? nullptr :
		hydrahook::dxgi::FindGetter(image, builds);
	if (!getter)
	{
		if (g_dxgiCatalog.Pending())
		{
			g_dxgiModuleStatus.store(static_cast<std::uint32_t>(DxgiModuleStatus::WaitingForCatalog), std::memory_order_release);
			return nullptr;
		}
		if (const auto& entry = g_dxgiCatalog.Entry())
			getter = hydrahook::dxgi::FindGetter(image, std::span(&*entry, 1));
	}
	g_dxgiGetterAddress.store(getter, std::memory_order_release);
	g_dxgiModuleStatus.store(static_cast<std::uint32_t>(getter ? DxgiModuleStatus::Supported : DxgiModuleStatus::Unsupported),
		std::memory_order_release);
	return getter;
}

static ID3D12CommandQueue* GetPrivateD3D12PresentQueue(IDXGISwapChain* chain)
{
	auto* queue = hydrahook::dxgi::QueryPresentQueue(chain, GetVerifiedDXGIGetterAddress());
	if (!queue)
		return nullptr;

	static std::atomic_flag logged{};
	if (!logged.test_and_set(std::memory_order_relaxed))
	{
		if (const auto logger = spdlog::get("HYDRAHOOK"))
			logger->info("Resolved the D3D12 presentation queue through the signature-matched DXGI getter");
	}
	return queue;
}
#endif

ID3D12CommandQueue* GetD3D12CommandQueueForSwapChain(IDXGISwapChain* pSwapChain, bool requireVerifiedQueue)
{
#ifndef HYDRAHOOK_NO_D3D12
	if (!pSwapChain)
		return nullptr;

	// 1. Exact association from swap-chain creation or a successful ResizeBuffers1.
	{
		SrwSharedLock lock(&g_d3d12QueueMapLock);
		const auto it = g_d3d12SwapChainToQueue.find(pSwapChain);
		if (it != g_d3d12SwapChainToQueue.end() && it->second)
		{
			it->second->AddRef();
			return it->second;
		}
	}
	// 2. Exact association for the current buffer on a known DXGI build.
#if defined(_M_X64) && !defined(_M_ARM64EC)
	if (auto* queue = GetPrivateD3D12PresentQueue(pSwapChain))
		return queue;
#endif
	if (requireVerifiedQueue)
		return nullptr;
	// 3. Device-scoped fallback captured from ExecuteCommandLists.
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device)
	{
		SrwSharedLock lock(&g_d3d12QueueMapLock);
		const auto devIt = g_d3d12DeviceToQueue.find(device.Get());
		if (devIt != g_d3d12DeviceToQueue.end() && devIt->second)
		{
			devIt->second->AddRef();
			return devIt->second;
		}
	}
#endif
	return nullptr;
}
