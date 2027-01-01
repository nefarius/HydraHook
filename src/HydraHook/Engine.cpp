/**
 * @file Engine.cpp
 * @brief HydraHook engine implementation - create, destroy, context, callbacks.
 *
 * Implements the public C API declared in HydraHookCore.h. Uses spdlog for
 * logging and maintains HMODULE-to-engine handle mapping.
 *
 * @internal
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


#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <stdarg.h>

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
#include "CrashHandler.h"
#include "Game/Game.h"
#include "Game/ArcFormat.h"
#include "Game/Shutdown.h"
#include "Utils/Global.h"
#include "Utils/Hook.h"
#include "Utils/SrwLock.h"

//
// Logging
// 
#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/async_logger.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

//
// STL
// 
#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

//
// Keep track of HINSTANCE/HANDLE to engine handle association
// 
static SRWLOCK g_EngineHostInstancesLock = SRWLOCK_INIT;
static std::vector<std::pair<HMODULE, PHYDRAHOOK_ENGINE>> g_EngineHostInstances;
static SRWLOCK g_engineDestroyLock = SRWLOCK_INIT;

namespace
{
	SRWLOCK g_hostLoggerLock = SRWLOCK_INIT;
	std::shared_ptr<spdlog::logger> g_hostLogger;
	std::shared_ptr<spdlog::logger> g_installedDefaultLogger;
	std::shared_ptr<spdlog::logger> g_syncLogger;
	std::shared_ptr<spdlog::details::thread_pool> g_logThreadPool;
	std::atomic<bool> g_hostLoggingEnabled{false};
	std::atomic<int> g_hostLogLevel{static_cast<int>(spdlog::level::off)};
	std::atomic<bool> g_asyncLoggingActive{false};

	void ResetHostLogger()
	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		g_hostLogger.reset();
	}

	void RememberInstalledDefaultLogger(const std::shared_ptr<spdlog::logger>& logger)
	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		g_installedDefaultLogger = logger;
	}

	std::shared_ptr<spdlog::logger> TakeInstalledDefaultLogger()
	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		auto installed = g_installedDefaultLogger;
		g_installedDefaultLogger.reset();
		return installed;
	}

	PHYDRAHOOK_ENGINE FindHostEngineUnlocked(HMODULE host)
	{
		for (const auto& kv : g_EngineHostInstances)
		{
			if (kv.first == host)
				return kv.second;
		}
		return nullptr;
	}

	void EraseHostEngineUnlocked(HMODULE host)
	{
		g_EngineHostInstances.erase(
			std::remove_if(g_EngineHostInstances.begin(), g_EngineHostInstances.end(),
				[host](const auto& kv) { return kv.first == host; }),
			g_EngineHostInstances.end());
	}

	HYDRAHOOK_ERROR RetainEngine(const std::shared_ptr<spdlog::logger>& logger, const char* reason)
	{
		g_hookDestructorDetachSuppressed = true;
		HydraHookPinWorkerModule();
		if (logger && !std::dynamic_pointer_cast<spdlog::async_logger>(logger))
			logger->warn("{}", reason);
		return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
	}
}


bool HydraHookPinWorkerModule()
{
	// PIN cannot be undone. The worker's code stays mapped for the process lifetime.
	HMODULE module = nullptr;
	return GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
		reinterpret_cast<LPCWSTR>(&HydraHookPinWorkerModule),
		&module) != FALSE;
}


HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineCreate(HMODULE HostInstance, PHYDRAHOOK_ENGINE_CONFIG EngineConfig,
                                                    PHYDRAHOOK_ENGINE* Engine)
{
	if (!EngineConfig)
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	// The first layout ends at DisableThreadQuitMonitoring. Do not include
	// trailing alignment padding or fields added in future versions.
	constexpr SIZE_T minimumConfigSize = offsetof(HYDRAHOOK_ENGINE_CONFIG, Shutdown) + sizeof(BOOL);
	const SIZE_T configSize = EngineConfig->Size;
	if (configSize < minimumConfigSize)
		return HYDRAHOOK_ERROR_INVALID_ENGINE_CONFIG;

	{
		SrwSharedLock lock(&g_EngineHostInstancesLock);
		if (FindHostEngineUnlocked(HostInstance))
			return HYDRAHOOK_ERROR_ENGINE_ALREADY_ALLOCATED;
	}

	HMODULE hMod;
	if (!GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCTSTR>(HostInstance),
		&hMod))
	{
		return HYDRAHOOK_ERROR_GET_MODULE_HANDLE_FAILED;
	}

	const auto engine = new (std::nothrow) HYDRAHOOK_ENGINE();

	if (!engine)
	{
		return HYDRAHOOK_ERROR_ENGINE_ALLOCATION_FAILED;
	}

	engine->HostInstance = HostInstance;
	engine->DllModule = hMod;
	HookActivityTracker::reset();
	auto& config = engine->EngineConfig;
	HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
	const SIZE_T copySize = configSize < sizeof(config) ? configSize : sizeof(config);
	CopyMemory(&config, EngineConfig, copySize);
	config.Size = copySize;

	//
	// Set up logging: disabled config uses a null sink. Otherwise try the process
	// directory, then the DLL directory, then the configured fallback path.
	//
	auto logger = spdlog::get("HYDRAHOOK");
	if (!logger)
	{
		if (!config.Logging.IsEnabled)
		{
			try
			{
				logger = std::make_shared<spdlog::logger>(
					"HYDRAHOOK",
					std::make_shared<spdlog::sinks::null_sink_mt>());
				spdlog::register_logger(logger);
			}
			catch (const std::exception&)
			{
				delete engine;
				return HYDRAHOOK_ERROR_CREATE_LOGGER_FAILED;
			}
		}
		else
		{
			const std::string processDir = HydraHook::Core::Util::get_process_directory();
			const std::string dllDir = HydraHook::Core::Util::get_module_directory(HostInstance);
			const char* configuredPath = config.Logging.FilePath;
			const std::string tempPath = configuredPath
				? HydraHook::Core::Util::expand_environment_variables(configuredPath)
				: std::string();

			auto tryCreateLogger = [](const std::string& path) -> bool
			{
				if (path.empty())
					return false;
				try
				{
					(void)spdlog::basic_logger_mt("HYDRAHOOK", path);
					return true;
				}
				catch (const std::exception&)
				{
					return false;
				}
			};

			if (!processDir.empty() && tryCreateLogger(processDir + "HydraHook.log"))
			{
				/* ok */
			}
			else if (!dllDir.empty() && tryCreateLogger(dllDir + "HydraHook.log"))
			{
				/* ok */
			}
			else if (!tempPath.empty())
			{
				tryCreateLogger(tempPath);
			}

			logger = spdlog::get("HYDRAHOOK");
			if (!logger)
			{
				try
				{
					logger = spdlog::stdout_color_mt("HYDRAHOOK");
				}
				catch (const std::exception&)
				{
					delete engine;
					return HYDRAHOOK_ERROR_CREATE_LOGGER_FAILED;
				}
			}
		}
	}

	if (!config.Logging.IsEnabled)
	{
		logger->set_level(spdlog::level::off);
		g_hostLoggingEnabled.store(false, std::memory_order_release);
		g_hostLogLevel.store(static_cast<int>(spdlog::level::off), std::memory_order_release);
	}
	else
	{
#if _DEBUG
		spdlog::set_level(spdlog::level::debug);
		logger->set_level(spdlog::level::debug);
		logger->flush_on(spdlog::level::debug);
		g_hostLogLevel.store(static_cast<int>(spdlog::level::debug), std::memory_order_release);
#else
		logger->set_level(spdlog::level::info);
		logger->flush_on(spdlog::level::info);
		g_hostLogLevel.store(static_cast<int>(spdlog::level::info), std::memory_order_release);
#endif
		g_hostLoggingEnabled.store(true, std::memory_order_release);
		spdlog::set_default_logger(logger);
		RememberInstalledDefaultLogger(logger);
	}

	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		g_syncLogger = spdlog::get("HYDRAHOOK");
	}

	logger = logger->clone("api");

	//
	// Install crash handler if enabled
	//
	if (config.CrashHandler.IsEnabled)
	{
		engine->CrashHandlerInstalled = HydraHookCrashHandlerInstall(engine) ? TRUE : FALSE;
	}

	//
	// Event to notify engine thread about termination
	// 
	engine->EngineCancellationEvent = CreateEvent(
		nullptr,
		FALSE, // Auto-reset event
		FALSE, // Initial state non-signaled
		nullptr // Unnamed event
	);

	if (engine->EngineCancellationEvent == nullptr)
	{
		logger->error("Failed to create the Engine Cancellation Event: {}", GetLastError());
		if (engine->CrashHandlerInstalled)
		{
			HydraHookCrashHandlerUninstall(engine);
			engine->CrashHandlerInstalled = FALSE;
		}
		if (!HydraHookCrashHandlerReferencesEngine(engine))
			delete engine;
		return HYDRAHOOK_ERROR_CREATE_EVENT_FAILED;
	}

	HydraHookIpcCreate(engine);

	logger->info("HydraHook engine initialized, attempting to launch main thread");

	//
	// Kickstart hooking the rendering pipeline
	// 
	// Suspended until the host is reserved, so the worker cannot run against an engine
	// that a losing create is about to delete.
	engine->EngineThread = CreateThread(
		nullptr,
		0,
		reinterpret_cast<LPTHREAD_START_ROUTINE>(HydraHookMainThread),
		engine,
		CREATE_SUSPENDED,
		nullptr
	);

	if (!engine->EngineThread)
	{
		logger->error("Could not create main thread, library unusable");
		if (engine->CrashHandlerInstalled)
		{
			HydraHookCrashHandlerUninstall(engine);
			engine->CrashHandlerInstalled = FALSE;
		}
		CloseHandle(engine->EngineCancellationEvent);
		HydraHookIpcClose(engine);
		if (!HydraHookCrashHandlerReferencesEngine(engine))
			delete engine;
		return HYDRAHOOK_ERROR_CREATE_THREAD_FAILED;
	}

	HYDRAHOOK_ERROR resumeError = HYDRAHOOK_ERROR_NONE;
	{
		SrwExclusiveLock lock(&g_EngineHostInstancesLock);
		if (FindHostEngineUnlocked(HostInstance))
			resumeError = HYDRAHOOK_ERROR_ENGINE_ALREADY_ALLOCATED;
		else
		{
			g_EngineHostInstances.emplace_back(HostInstance, engine);
			if (ResumeThread(engine->EngineThread) == static_cast<DWORD>(-1))
			{
				EraseHostEngineUnlocked(HostInstance);
				resumeError = HYDRAHOOK_ERROR_CREATE_THREAD_FAILED;
			}
		}
	}
	if (resumeError != HYDRAHOOK_ERROR_NONE)
	{
		// The thread has not executed. Terminating it cannot race the worker.
		TerminateThread(engine->EngineThread, 0);
		if (engine->CrashHandlerInstalled)
			HydraHookCrashHandlerUninstall(engine);
		CloseHandle(engine->EngineCancellationEvent);
		CloseHandle(engine->EngineThread);
		HydraHookIpcClose(engine);
		if (!HydraHookCrashHandlerReferencesEngine(engine))
			delete engine;
		return resumeError;
	}

	logger->info("Main thread created successfully");

	if (Engine)
	{
		*Engine = engine;
	}

	return HYDRAHOOK_ERROR_NONE;
}

static HYDRAHOOK_ERROR DestroyEngine(HMODULE HostInstance, bool (*detachFreeLibraryHook)() noexcept)
{
	const bool explicitUnload = detachFreeLibraryHook != nullptr;
	const auto incomplete = [explicitUnload](const std::shared_ptr<spdlog::logger>& logger, const char* reason)
	{
		return explicitUnload ? HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE : RetainEngine(logger, reason);
	};
	// Explicit unload may block on the logger lock, so clone before taking
	// the destroy lock. DllMain does not log: a sync warn can flush under the
	// loader lock and delay the no-wait retain path.
	auto logger = explicitUnload ? HydraHookCloneRegisteredLogger("api") : nullptr;
	SrwTryExclusiveLock destroy(&g_engineDestroyLock);
	if (!destroy)
		return incomplete(logger, "Engine kept alive; another destroy is running");

	PHYDRAHOOK_ENGINE engine = nullptr;
	{
		SrwTryExclusiveLock lock(&g_EngineHostInstancesLock);
		if (!lock)
			return incomplete(logger, "Engine kept alive; host map lock is busy");
		engine = FindHostEngineUnlocked(HostInstance);
		if (!engine)
			return HYDRAHOOK_ERROR_INVALID_HMODULE_HANDLE;
	}

	{
		// Unhook holds this lock for its worker wait. Blocking here would wait
		// under the loader lock, so a busy lock keeps the engine allocated.
		SrwTryExclusiveLock lifecycle(&engine->LifecycleLock);
		if (!lifecycle)
			return incomplete(logger, "Engine kept alive; lifecycle lock is busy");
		if (explicitUnload)
		{
			engine->RehookDisabled.store(true, std::memory_order_release);
			engine->FreeLibraryHookActive.store(true, std::memory_order_release);
			PerformShutdownCleanup(engine, ShutdownOrigin::FreeLibraryHook);
		}
		else
		{
			PerformShutdownCleanup(engine, ShutdownOrigin::DllMainProcessDetach);
		}
	}

	// DllMain cannot wait: the worker may need the loader lock. A finished
	// cleanup flag is not enough, because Unhook sets it before the worker exits.
	// Rehook closes and replaces EngineThread under this lock, so the read stays inside it.
	{
		SrwTryExclusiveLock lifecycle(&engine->LifecycleLock);
		if (!lifecycle)
			return incomplete(logger, "Engine kept alive; lifecycle lock is busy");

		const bool onWorker = engine->EngineThread != nullptr
			&& GetThreadId(engine->EngineThread) == GetCurrentThreadId();
		bool workerExited = engine->EngineThread == nullptr;
		if (!workerExited && !onWorker)
			workerExited = WaitForSingleObject(engine->EngineThread, 0) == WAIT_OBJECT_0;
		if (!workerExited)
			return incomplete(logger, "Engine kept alive; worker is still running");
	}

	// TerminateThread can signal the worker before it closes the tracker.
	// A false DrainIncomplete flag is not a drain. Shut the tracker first so a
	// callback cannot pass the check and then enter.
	HookActivityTracker::shutdown();
	if (!HookActivityTracker::drain(0))
		return incomplete(logger, "Engine kept alive; hook callbacks are still running");

	{
		// A rehook callback takes this lock while it replaces the worker. Trying
		// again here, after the exited-worker check, catches that replacement.
		SrwTryExclusiveLock lifecycle(&engine->LifecycleLock);
		if (!lifecycle)
			return incomplete(logger, "Engine kept alive; lifecycle lock is busy");

		if (!HydraHookIpcAbandonRehookWait(engine))
			return incomplete(logger, "Engine kept alive; rehook callback is running");

		if (engine->EngineThread != nullptr
			&& WaitForSingleObject(engine->EngineThread, 0) != WAIT_OBJECT_0)
			return incomplete(logger, "Engine kept alive; worker is still running");
	}

	// Abandon excludes new registrations and live engine accesses. A callback
	// may still be returning through DLL code after publishing its final phase.
	// Only explicit unload runs outside the loader lock and can join that tail.
	if (explicitUnload && engine->RehookWait)
		WaitForThreadpoolWaitCallbacks(engine->RehookWait, TRUE);

	bool lastEngine = false;
	{
		SrwTryExclusiveLock lock(&g_EngineHostInstancesLock);
		if (!lock)
			return incomplete(logger, "Engine kept alive; host map lock is busy");
		// No remaining contention checks can abort after the eject hook is removed.
		if (explicitUnload && !detachFreeLibraryHook())
			return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
		EraseHostEngineUnlocked(HostInstance);
		lastEngine = g_EngineHostInstances.empty();
	}
	g_hookDestructorDetachSuppressed = false;

	if (logger)
		logger->info("Freeing remaining resources");

	if (PVOID ctx = engine->CustomContext.exchange(nullptr, std::memory_order_acq_rel))
	{
		free(ctx);
	}

	if (engine->CrashHandlerInstalled)
	{
		HydraHookCrashHandlerUninstall(engine);
		engine->CrashHandlerInstalled = FALSE;
	}

	HydraHookIpcClose(engine);

	if (engine->EngineCancellationEvent)
	{
		CloseHandle(engine->EngineCancellationEvent);
	}
	if (engine->EngineThread)
	{
		CloseHandle(engine->EngineThread);
	}

	if (logger)
	{
		logger->info("Engine shutdown complete");
		logger->flush();
	}

	if (HydraHookCrashHandlerReferencesEngine(engine))
	{
		// A dump writer may still read this engine. Deleting it here would race that
		// writer, and waiting would deadlock DllMain against the loader lock.
	}
	else
	{
		delete engine;
	}

	if (lastEngine)
	{
		ResetHostLogger();
		const auto installedDefault = TakeInstalledDefaultLogger();
		if (installedDefault && spdlog::default_logger() == installedDefault)
		{
			spdlog::set_default_logger(std::make_shared<spdlog::logger>(
				"hydrahook-default",
				std::make_shared<spdlog::sinks::null_sink_mt>()));
		}
		spdlog::drop("HYDRAHOOK");
		g_hostLoggingEnabled.store(false, std::memory_order_release);
		g_hostLogLevel.store(static_cast<int>(spdlog::level::off), std::memory_order_release);
	}

	return HYDRAHOOK_ERROR_NONE;
}

HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineDestroy(HMODULE HostInstance)
{
	return DestroyEngine(HostInstance, nullptr);
}

HYDRAHOOK_ERROR HydraHookEngineDestroyBeforeUnload(HMODULE host, bool (*detachFreeLibraryHook)() noexcept)
{
	return DestroyEngine(host, detachFreeLibraryHook);
}

extern "C" HYDRAHOOK_D3D_VERSION HydraHookEngineGameVersionForTest(PHYDRAHOOK_ENGINE engine)
{
	return engine != nullptr ? engine->GameVersion.load(std::memory_order_acquire) : HydraHookDirect3DVersionUnknown;
}

extern "C" void HydraHookEngineSetLifecycleLockForTest(PHYDRAHOOK_ENGINE engine, BOOL acquire)
{
	if (!engine)
		return;
	if (acquire)
		AcquireSRWLockExclusive(&engine->LifecycleLock);
	else
		ReleaseSRWLockExclusive(&engine->LifecycleLock);
}

HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineUnhook(PHYDRAHOOK_ENGINE Engine)
{
	if (!Engine)
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	SrwExclusiveLock lifecycle(&Engine->LifecycleLock);

	if (!Engine->EngineThread)
	{
		return HYDRAHOOK_ERROR_NONE;
	}

	// The worker cannot wait for itself
	if (GetThreadId(Engine->EngineThread) == GetCurrentThreadId())
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	// Keep the DLL loaded even if another shutdown path already claimed cleanup
	Engine->SkipDllUnloadOnExit.store(true, std::memory_order_release);

	PerformShutdownCleanup(Engine, ShutdownOrigin::ManualUnhook);

	// PerformShutdownCleanup returns early when another path owns cleanup, and
	// never terminates the worker on a manual unhook; confirm the worker is gone
	// before releasing its handle or any engine state.
	if (WaitForSingleObject(Engine->EngineThread, 8000) != WAIT_OBJECT_0)
	{
		return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
	}

	// The worker exits even if a callback outlives the drain timeout; keep the
	// engine until those callbacks have returned.
	if (Engine->DrainIncomplete.load(std::memory_order_acquire))
	{
		if (!HookActivityTracker::drain(1000))
		{
			return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
		}

		ZeroMemory(&Engine->EventsD3D9, sizeof(Engine->EventsD3D9));
		ZeroMemory(&Engine->EventsD3D10, sizeof(Engine->EventsD3D10));
		ZeroMemory(&Engine->EventsD3D11, sizeof(Engine->EventsD3D11));
		ZeroMemory(&Engine->EventsD3D12, sizeof(Engine->EventsD3D12));
		{
			SrwExclusiveLock lock(&Engine->ArcCallbackLock);
			Engine->EventsARC = {};
		}
		CoreAudioHooking::ResetFormats();
		Engine->DrainIncomplete.store(false, std::memory_order_release);
	}

	CloseHandle(Engine->EngineThread);
	Engine->EngineThread = nullptr;

	ClearRenderPipeline(Engine->RenderPipeline);
	Engine->GameVersion = HydraHookDirect3DVersionUnknown;

	return HYDRAHOOK_ERROR_NONE;
}

HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineRehook(PHYDRAHOOK_ENGINE Engine)
{
	if (!Engine)
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	SrwExclusiveLock lifecycle(&Engine->LifecycleLock);
	HydraHookIpcDisarmRehookWait(Engine);
	// Destroy sets this flag under the same lock. Do not start a worker after that.
	if (Engine->RehookDisabled.load(std::memory_order_acquire))
		return HYDRAHOOK_ERROR_NONE;

	if (Engine->EngineThread)
	{
		if (WaitForSingleObject(Engine->EngineThread, 0) == WAIT_TIMEOUT)
		{
			return HYDRAHOOK_ERROR_NONE;
		}

		if (Engine->DrainIncomplete.load(std::memory_order_acquire)
			&& !HookActivityTracker::drain(0))
		{
			return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
		}

		CloseHandle(Engine->EngineThread);
		Engine->EngineThread = nullptr;
	}

	Engine->DrainIncomplete.store(false, std::memory_order_release);
	CoreAudioHooking::ResetFormats();
	HookActivityTracker::reset();
	Engine->ShutdownCleanupDone.store(false);
	Engine->FreeLibraryHookActive.store(false);
	Engine->SkipDllUnloadOnExit.store(false);
	ResetEvent(Engine->EngineCancellationEvent);

	Engine->EventsD3D9 = Engine->SavedEventsD3D9;
	Engine->EventsD3D10 = Engine->SavedEventsD3D10;
	Engine->EventsD3D11 = Engine->SavedEventsD3D11;
	Engine->EventsD3D12 = Engine->SavedEventsD3D12;
	{
		SrwExclusiveLock lock(&Engine->ArcCallbackLock);
		Engine->EventsARC = Engine->SavedEventsARC;
	}

	ClearRenderPipeline(Engine->RenderPipeline);
	Engine->GameVersion = HydraHookDirect3DVersionUnknown;
	Engine->LastShutdownOrigin.store(HydraHookIpcShutdownOriginNone, std::memory_order_release);
	Engine->IpcGeneration.fetch_add(1, std::memory_order_acq_rel);
	HydraHookIpcPublish(Engine, HydraHookIpcStateInitializing, HydraHookIpcShutdownOriginNone, 0, 0);

	Engine->EngineThread = CreateThread(
		nullptr,
		0,
		reinterpret_cast<LPTHREAD_START_ROUTINE>(HydraHookMainThread),
		Engine,
		0,
		nullptr
	);

	if (!Engine->EngineThread)
	{
		Engine->ShutdownCleanupDone.store(true);
		const std::uint32_t flags = Engine->RehookDisabled.load(std::memory_order_acquire) || !Engine->RehookWait
			                            ? 0u
			                            : HydraHookIpcFlagRehookSupported;
		HydraHookIpcPublish(Engine, HydraHookIpcStateStopped, HydraHookIpcShutdownOriginNone, 0, flags);
		// The rehook callback arms after this returns. Arming here would drop InCallback first,
		// and that later call would use a freed engine.
		const std::int32_t phase = Engine->RehookWaitPhase.load(std::memory_order_acquire);
		if (flags != 0
			&& phase != HydraHookIpcPhaseInCallback
			&& phase != HydraHookIpcPhaseInCallbackExternal)
			HydraHookIpcArmRehookWait(Engine);
		return HYDRAHOOK_ERROR_CREATE_THREAD_FAILED;
	}

	return HYDRAHOOK_ERROR_NONE;
}

HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineAllocCustomContext(PHYDRAHOOK_ENGINE Engine, PVOID* Context,
                                                                size_t ContextSize)
{
	if (!Engine || !Context)
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	if (Engine->CustomContext.load(std::memory_order_acquire))
	{
		const auto result = HydraHookEngineFreeCustomContext(Engine);
		if (result != HYDRAHOOK_ERROR_NONE)
			return result;
	}

	void* block = malloc(ContextSize);

	if (!block)
	{
		return HYDRAHOOK_ERROR_CONTEXT_ALLOCATION_FAILED;
	}

	// Zero before publishing: other threads may read Engine->CustomContext concurrently.
	ZeroMemory(block, ContextSize);
	Engine->CustomContext.store(block, std::memory_order_release);
	*Context = block;

	return HYDRAHOOK_ERROR_NONE;
}

HYDRAHOOK_API HYDRAHOOK_ERROR HydraHookEngineFreeCustomContext(PHYDRAHOOK_ENGINE Engine)
{
	if (!Engine)
	{
		return HYDRAHOOK_ERROR_INVALID_ENGINE_HANDLE;
	}

	SrwExclusiveLock lock(&Engine->ArcCallbackLock);
	if (Engine->ArcContextUsers.load(std::memory_order_acquire))
		return HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE;
	Engine->ArcContext = nullptr;
	PVOID ctx = Engine->CustomContext.exchange(nullptr, std::memory_order_acq_rel);
	lock.unlock();
	free(ctx);

	return HYDRAHOOK_ERROR_NONE;
}

HYDRAHOOK_API PVOID HydraHookEngineGetCustomContext(PHYDRAHOOK_ENGINE Engine)
{
	if (!Engine)
	{
		return nullptr;
	}

	return Engine->CustomContext.load(std::memory_order_acquire);
}

HYDRAHOOK_API BOOL HydraHookEngineAreCallbacksDrained(PHYDRAHOOK_ENGINE Engine)
{
	if (!Engine)
	{
		return FALSE;
	}

	return Engine->DrainIncomplete.load(std::memory_order_acquire) ? FALSE : TRUE;
}

#ifndef HYDRAHOOK_NO_D3D9

HYDRAHOOK_API VOID HydraHookEngineSetD3D9EventCallbacks(PHYDRAHOOK_ENGINE Engine,
                                                        PHYDRAHOOK_D3D9_EVENT_CALLBACKS Callbacks)
{
	if (Engine && Callbacks)
	{
		Engine->EventsD3D9 = *Callbacks;
		Engine->SavedEventsD3D9 = *Callbacks;
	}
}

HYDRAHOOK_API PHYDRAHOOK_ENGINE HydraHookEngineGetHandleFromD3D9Device(LPDIRECT3DDEVICE9 Device)
{
	if (Device == nullptr)
	{
		return nullptr;
	}

	SrwSharedLock lock(&g_EngineHostInstancesLock);
	for (const auto& kv : g_EngineHostInstances)
	{
		const auto& engine = kv.second;

		if (LoadRenderPipelinePtr(engine->RenderPipeline.pD3D9Device) == Device)
		{
			return engine;
		}
	}

	// Several devices can present concurrently and only one is tracked. This module normally
	// hosts one engine, which then is the only candidate.
	if (Device != nullptr && g_EngineHostInstances.size() == 1)
		return g_EngineHostInstances.front().second;

	return nullptr;
}

HYDRAHOOK_API PHYDRAHOOK_ENGINE HydraHookEngineGetHandleFromD3D9ExDevice(LPDIRECT3DDEVICE9EX Device)
{
	if (Device == nullptr)
	{
		return nullptr;
	}

	SrwSharedLock lock(&g_EngineHostInstancesLock);
	for (const auto& kv : g_EngineHostInstances)
	{
		const auto& engine = kv.second;

		if (LoadRenderPipelinePtr(engine->RenderPipeline.pD3D9ExDevice) == Device)
		{
			return engine;
		}
	}

	// Several devices can present concurrently and only one is tracked. This module normally
	// hosts one engine, which then is the only candidate.
	if (Device != nullptr && g_EngineHostInstances.size() == 1)
		return g_EngineHostInstances.front().second;

	return nullptr;
}

#endif

#ifndef HYDRAHOOK_NO_D3D10

HYDRAHOOK_API VOID HydraHookEngineSetD3D10EventCallbacks(PHYDRAHOOK_ENGINE Engine,
                                                         PHYDRAHOOK_D3D10_EVENT_CALLBACKS Callbacks)
{
	if (Engine && Callbacks)
	{
		Engine->EventsD3D10 = *Callbacks;
		Engine->SavedEventsD3D10 = *Callbacks;
	}
}

HYDRAHOOK_API PHYDRAHOOK_ENGINE HydraHookEngineGetHandleFromD3D10SwapChain(IDXGISwapChain* SwapChain)
{
	if (SwapChain == nullptr)
		return nullptr;

	SrwSharedLock lock(&g_EngineHostInstancesLock);
	for (const auto& kv : g_EngineHostInstances)
	{
		const auto& engine = kv.second;

		if (LoadRenderPipelinePtr(engine->RenderPipeline.pSwapChain) == SwapChain)
		{
			return engine;
		}
	}

	// A game can own several swap chains and only the latest presented one is tracked. This
	// module normally hosts one engine, which then is the only candidate.
	if (g_EngineHostInstances.size() == 1)
		return g_EngineHostInstances.front().second;

	return nullptr;
}

#endif

#ifndef HYDRAHOOK_NO_D3D11

HYDRAHOOK_API VOID HydraHookEngineSetD3D11EventCallbacks(PHYDRAHOOK_ENGINE Engine,
                                                         PHYDRAHOOK_D3D11_EVENT_CALLBACKS Callbacks)
{
	if (Engine && Callbacks)
	{
		Engine->EventsD3D11 = *Callbacks;
		Engine->SavedEventsD3D11 = *Callbacks;
	}
}

#endif

#ifndef HYDRAHOOK_NO_D3D12

HYDRAHOOK_API VOID HydraHookEngineSetD3D12EventCallbacks(PHYDRAHOOK_ENGINE Engine,
                                                         PHYDRAHOOK_D3D12_EVENT_CALLBACKS Callbacks)
{
	if (Engine && Callbacks)
	{
		Engine->EventsD3D12 = *Callbacks;
		Engine->SavedEventsD3D12 = *Callbacks;
	}
}

HYDRAHOOK_API ID3D12CommandQueue* HydraHookEngineGetD3D12CommandQueue(IDXGISwapChain* pSwapChain)
{
	return GetD3D12CommandQueueForSwapChain(pSwapChain);
}

HYDRAHOOK_API ID3D12CommandQueue* HydraHookEngineGetVerifiedD3D12CommandQueue(IDXGISwapChain* pSwapChain)
{
	return GetD3D12CommandQueueForSwapChain(pSwapChain, true);
}

HYDRAHOOK_API BOOL HydraHookEngineDeferD3D12Resize(PHYDRAHOOK_EVT_PRE_EXTENSION Extension)
{
	auto* resize = D3D12ResizeCallbackScope::Current;
	if (!resize || resize != Extension)
		return FALSE;
	resize->Deferred = true;
	return TRUE;
}

#endif

#ifndef HYDRAHOOK_NO_COREAUDIO

HYDRAHOOK_API VOID HydraHookEngineSetARCEventCallbacks(PHYDRAHOOK_ENGINE Engine,
                                                       PHYDRAHOOK_ARC_EVENT_CALLBACKS Callbacks)
{
	if (Engine && Callbacks)
	{
		SrwExclusiveLock lock(&Engine->ArcCallbackLock);
		Engine->ArcContext = Engine->CustomContext.load(std::memory_order_acquire);
		Engine->EventsARC = *Callbacks;
		Engine->SavedEventsARC = *Callbacks;
	}
}

HYDRAHOOK_API BOOL HydraHookEngineGetARCCallResult(PHYDRAHOOK_EVT_POST_EXTENSION Extension, HRESULT* Result)
{
	const auto* scope = ArcPostCallbackScope::Current;
	if (!scope || !Extension || scope->Extension != Extension || !Result)
		return FALSE;
	*Result = scope->Result;
	return TRUE;
}

HYDRAHOOK_API BOOL HydraHookEngineGetARCFormat(IAudioRenderClient* Client, PHYDRAHOOK_ARC_FORMAT Format)
{
	return Format && Format->Size >= sizeof(*Format) && CoreAudioHooking::LookupFormat(Client, *Format);
}

HYDRAHOOK_API BOOL HydraHookEngineGetARCFormatWithRecovery(
	IAudioRenderClient* Client, PHYDRAHOOK_ARC_FORMAT Format, BOOL* Recovered)
{
	if (!Recovered)
		return FALSE;
	*Recovered = FALSE;
	return Format && Format->Size >= sizeof(*Format) && CoreAudioHooking::LookupFormat(Client, *Format, Recovered);
}

#endif

void HydraHookLoggingEnableAsync()
{
	if (!g_hostLoggingEnabled.load(std::memory_order_acquire))
		return;

	SrwExclusiveLock lock(&g_hostLoggerLock);
	if (g_asyncLoggingActive.load(std::memory_order_acquire))
		return;

	auto sync = spdlog::get("HYDRAHOOK");
	if (!sync || std::dynamic_pointer_cast<spdlog::async_logger>(sync))
		return;

	try
	{
		auto pool = std::make_shared<spdlog::details::thread_pool>(4096, 1);
		auto asyncLogger = std::make_shared<spdlog::async_logger>(
			"HYDRAHOOK",
			sync->sinks().begin(),
			sync->sinks().end(),
			pool,
			spdlog::async_overflow_policy::overrun_oldest);
		asyncLogger->set_level(sync->level());
#if _DEBUG
		asyncLogger->flush_on(spdlog::level::debug);
#else
		asyncLogger->flush_on(spdlog::level::info);
#endif
		const bool wasDefault = spdlog::default_logger() == sync;
		spdlog::drop("HYDRAHOOK");
		spdlog::register_logger(asyncLogger);
		if (wasDefault)
		{
			spdlog::set_default_logger(asyncLogger);
			g_installedDefaultLogger = asyncLogger;
		}

		g_syncLogger = sync;
		g_logThreadPool = std::move(pool);
		g_hostLogger.reset();
		g_asyncLoggingActive.store(true, std::memory_order_release);
	}
	catch (const std::exception&)
	{
		try
		{
			if (!spdlog::get("HYDRAHOOK"))
				spdlog::register_logger(sync);
		}
		catch (const std::exception&)
		{
		}
	}
}

void HydraHookLoggingDisableAsync()
{
	std::shared_ptr<spdlog::logger> asyncLogger;
	std::shared_ptr<spdlog::logger> sync;
	std::shared_ptr<spdlog::details::thread_pool> pool;
	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		if (!g_asyncLoggingActive.load(std::memory_order_acquire))
			return;
		asyncLogger = spdlog::get("HYDRAHOOK");
		sync = g_syncLogger;
		g_syncLogger.reset();
		pool = std::move(g_logThreadPool);
		g_hostLogger.reset();
		g_asyncLoggingActive.store(false, std::memory_order_release);
	}

	if (asyncLogger)
		asyncLogger->flush();

	if (sync)
	{
		SrwExclusiveLock lock(&g_hostLoggerLock);
		const bool wasDefault = asyncLogger && spdlog::default_logger() == asyncLogger;
		spdlog::drop("HYDRAHOOK");
		try
		{
			spdlog::register_logger(sync);
			if (wasDefault)
			{
				spdlog::set_default_logger(sync);
				g_installedDefaultLogger = sync;
			}
		}
		catch (const std::exception&)
		{
		}
		g_hostLogger.reset();
	}

	pool.reset();
}

std::shared_ptr<spdlog::logger> HydraHookCloneRegisteredLogger(const char* channel)
{
	SrwSharedLock lock(&g_hostLoggerLock);
	auto base = spdlog::get("HYDRAHOOK");
	if (!base)
		return nullptr;
	return channel ? base->clone(channel) : base;
}

/**
 * @brief Returns a cached host-scoped logger clone for the process-wide "HYDRAHOOK" logger.
 *
 * The returned logger is created once on first call and reused for subsequent calls. If the
 * process-wide "HYDRAHOOK" logger is not available, this function returns `nullptr`.
 *
 * @return std::shared_ptr<spdlog::logger> Shared pointer to the cloned "host" logger, or `nullptr` if the base logger does not exist.
 */
static std::shared_ptr<spdlog::logger> GetHostLogger()
{
	{
		SrwSharedLock lock(&g_hostLoggerLock);
		if (g_hostLogger)
			return g_hostLogger;
	}

	SrwExclusiveLock lock(&g_hostLoggerLock);
	if (g_hostLogger)
		return g_hostLogger;
	auto base = spdlog::get("HYDRAHOOK");
	if (!base)
		return nullptr;
	g_hostLogger = base->clone("host");
	return g_hostLogger;
}

/**
 * @brief Format a printf-style message and emit it to the host logger at the specified level.
 *
 * Formats the provided `Format` string with `args` into a stack buffer when it fits, then logs
 * through the host-scoped logger. Disabled logging returns before taking a lock or formatting.
 *
 * @param level Log severity level to use when emitting the message.
 * @param Format printf-style format string describing the message.
 * @param args   Variadic argument list corresponding to `Format`.
 */
static void HydraHookEngineLogImpl(spdlog::level::level_enum level, LPCSTR Format, va_list args)
{
	if (!g_hostLoggingEnabled.load(std::memory_order_relaxed))
		return;
	if (static_cast<int>(level) < g_hostLogLevel.load(std::memory_order_relaxed))
		return;
	if (!Format)
		return;

	auto logger = GetHostLogger();
	if (!logger || !logger->should_log(level))
		return;

	char stack[512];
	va_list copy;
	va_copy(copy, args);
	const int needed = vsnprintf(stack, sizeof(stack), Format, copy);
	va_end(copy);
	if (needed < 0)
		return;

	if (static_cast<size_t>(needed) < sizeof(stack))
	{
		logger->log(level, std::string_view(stack, static_cast<size_t>(needed)));
		return;
	}

	std::string message(static_cast<size_t>(needed) + 1, '\0');
	vsnprintf(message.data(), message.size(), Format, args);
	message.resize(static_cast<size_t>(needed));
	logger->log(level, message);
}

_Use_decl_annotations_
HYDRAHOOK_API VOID HydraHookEngineLogDebug(LPCSTR Format, ...)
{
	va_list args;
	va_start(args, Format);
	HydraHookEngineLogImpl(spdlog::level::debug, Format, args);
	va_end(args);
}

_Use_decl_annotations_
HYDRAHOOK_API VOID HydraHookEngineLogInfo(LPCSTR Format, ...)
{
	va_list args;
	va_start(args, Format);
	HydraHookEngineLogImpl(spdlog::level::info, Format, args);
	va_end(args);
}

_Use_decl_annotations_
HYDRAHOOK_API VOID HydraHookEngineLogWarning(LPCSTR Format, ...)
{
	va_list args;
	va_start(args, Format);
	HydraHookEngineLogImpl(spdlog::level::warn, Format, args);
	va_end(args);
}

_Use_decl_annotations_
HYDRAHOOK_API VOID HydraHookEngineLogError(LPCSTR Format, ...)
{
	va_list args;
	va_start(args, Format);
	HydraHookEngineLogImpl(spdlog::level::err, Format, args);
	va_end(args);
}
