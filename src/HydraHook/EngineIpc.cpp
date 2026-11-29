/**
 * @file EngineIpc.cpp
 * @brief Shared-memory engine status block and thread-pool rehook wait.
 *
 * @internal
 * @copyright MIT License (c) 2018-2026 Benjamin Höglinger-Stelzer
 */

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include "HydraHook/Engine/HydraHookCore.h"
#include "HydraHook/Engine/HydraHookDirect3D9.h"
#include "HydraHook/Engine/HydraHookDirect3D10.h"
#include "HydraHook/Engine/HydraHookDirect3D11.h"
#include "HydraHook/Engine/HydraHookDirect3D12.h"
#include "HydraHook/Engine/HydraHookCoreAudio.h"

#include "EngineIpc.h"
#include "Engine.h"
#include "Utils/SrwLock.h"

#include <spdlog/spdlog.h>

#include <cstring>

std::atomic<HydraHookIpcRehookHold> HydraHookIpcRehookHoldForTest{nullptr};

namespace
{
	void LogIpc(const char* message, DWORD error)
	{
		const auto logger = spdlog::get("HYDRAHOOK");
		if (logger)
			logger->warn("{} ({})", message, error);
	}

	bool CallbackOwnsPhase(std::int32_t phase)
	{
		return phase == HydraHookIpcPhaseInCallback || phase == HydraHookIpcPhaseInCallbackExternal;
	}

	// Drops this callback's ownership. The phase store is the last engine access.
	void ReleaseOwnedRehookPhase(PHYDRAHOOK_ENGINE engine, std::int32_t next)
	{
		engine->RehookOwnerThread.store(0, std::memory_order_release);
		std::int32_t owned = HydraHookIpcPhaseInCallback;
		if (!engine->RehookWaitPhase.compare_exchange_strong(owned, next)
			&& owned == HydraHookIpcPhaseInCallbackExternal)
		{
			engine->RehookWaitPhase.compare_exchange_strong(owned, next);
		}
	}

	// Relative 100ms. The callback uses this when the request is already accepted but cannot run yet.
	// Phase stays InCallback until the last engine access, so abandon cannot free the engine first.
	void QueueRehookRetry(PHYDRAHOOK_ENGINE engine)
	{
		if (!engine)
			return;

		const auto finish = [&](std::int32_t next)
		{
			ReleaseOwnedRehookPhase(engine, next);
		};

		if (!engine->RehookWait || !engine->RehookEvent || engine->RehookDisabled.load(std::memory_order_acquire))
		{
			finish(HydraHookIpcPhaseIdle);
			return;
		}

		ULARGE_INTEGER due;
		due.QuadPart = static_cast<ULONGLONG>(static_cast<LONGLONG>(-100) * 10000);
		FILETIME timeout;
		timeout.dwLowDateTime = due.LowPart;
		timeout.dwHighDateTime = due.HighPart;
		SetThreadpoolWait(engine->RehookWait, engine->RehookEvent, &timeout);

		if (engine->RehookDisabled.load(std::memory_order_acquire)
			&& SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr))
		{
			finish(HydraHookIpcPhaseIdle);
			return;
		}

		finish(HydraHookIpcPhaseArmed);
	}

	VOID CALLBACK HydraHookIpcOnRehook(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WAIT, TP_WAIT_RESULT)
	{
		auto* target = static_cast<PHYDRAHOOK_ENGINE>(context);
		if (!target)
			return;

		// A retry publishes its wait before it leaves InCallback. If this callback arrives in that window,
		// wait until the publisher stores Armed, then take ownership. Idle means the publisher cancelled it.
		std::int32_t expected = HydraHookIpcPhaseArmed;
		while (!target->RehookWaitPhase.compare_exchange_strong(expected, HydraHookIpcPhaseInCallback))
		{
			if (!CallbackOwnsPhase(expected))
				return;
			expected = HydraHookIpcPhaseArmed;
			SwitchToThread();
		}

		target->RehookOwnerThread.store(GetCurrentThreadId(), std::memory_order_release);

		const auto leave = [&]()
		{
			// A worker may have registered a wait under InCallbackExternal. Keep that registration.
			target->RehookOwnerThread.store(0, std::memory_order_release);
			std::int32_t owned = HydraHookIpcPhaseInCallback;
			if (target->RehookWaitPhase.compare_exchange_strong(owned, HydraHookIpcPhaseIdle))
				return;
			if (owned == HydraHookIpcPhaseInCallbackExternal)
				target->RehookWaitPhase.compare_exchange_strong(owned, HydraHookIpcPhaseArmed);
		};

		if (target->RehookDisabled.load(std::memory_order_acquire))
		{
			leave();
			return;
		}

		bool retry = false;
		HANDLE thread = nullptr;
		{
			SrwTryExclusiveLock lifecycle(&target->LifecycleLock);
			if (lifecycle)
			{
				if (target->EngineThread != nullptr
					&& !DuplicateHandle(GetCurrentProcess(), target->EngineThread, GetCurrentProcess(), &thread,
					                    SYNCHRONIZE, FALSE, 0))
				{
					thread = nullptr;
					retry = true;
				}
			}
			else
			{
				retry = true;
			}
		}

		if (thread != nullptr)
		{
			const DWORD waited = WaitForSingleObject(thread, 1000);
			CloseHandle(thread);
			if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED)
				retry = true;
		}

		if (target->RehookDisabled.load(std::memory_order_acquire))
		{
			leave();
			return;
		}

		if (retry)
		{
			QueueRehookRetry(target);
			return;
		}

		const HYDRAHOOK_ERROR error = HydraHookEngineRehook(target);
		if (error != HYDRAHOOK_ERROR_NONE)
		{
			// Arm may drop this callback's ownership. Do not touch the engine after it returns.
			HydraHookIpcArmRehookWait(target);
			return;
		}

		if (const HydraHookIpcRehookHold hold = HydraHookIpcRehookHoldForTest.load(std::memory_order_acquire))
			hold(target);

		leave();
	}
}

void HydraHookIpcCreate(PHYDRAHOOK_ENGINE engine)
{
	if (!engine)
		return;

	wchar_t stateName[96] = {};
	wchar_t rehookName[96] = {};
	HydraHookIpcFormatNames(GetCurrentProcessId(), reinterpret_cast<std::uintptr_t>(engine->HostInstance), stateName,
	                        96, rehookName, 96);

	SetLastError(ERROR_SUCCESS);
	const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
	                                          static_cast<DWORD>(sizeof(HydraHookIpcStatus)), stateName);
	if (!mapping)
	{
		LogIpc("HydraHook status section was not created", GetLastError());
		return;
	}
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		LogIpc("HydraHook status section already exists", ERROR_ALREADY_EXISTS);
		CloseHandle(mapping);
		return;
	}

	void* view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(HydraHookIpcStatus));
	if (!view)
	{
		LogIpc("HydraHook status section could not be mapped", GetLastError());
		CloseHandle(mapping);
		return;
	}

	std::memset(view, 0, sizeof(HydraHookIpcStatus));
	auto* status = static_cast<HydraHookIpcStatus*>(view);
	status->Version = HydraHookIpcVersion;
	status->Size = static_cast<std::uint32_t>(sizeof(HydraHookIpcStatus));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->Magic), static_cast<LONG>(HydraHookIpcMagic));

	SetLastError(ERROR_SUCCESS);
	HANDLE rehookEvent = CreateEventW(nullptr, FALSE, FALSE, rehookName);
	const DWORD rehookError = GetLastError();
	if (!rehookEvent || rehookError == ERROR_ALREADY_EXISTS)
	{
		LogIpc("HydraHook rehook event was not created", rehookError);
		if (rehookEvent)
			CloseHandle(rehookEvent);
		rehookEvent = nullptr;
	}

	PTP_WAIT rehookWait = nullptr;
	if (rehookEvent)
	{
		rehookWait = CreateThreadpoolWait(&HydraHookIpcOnRehook, engine, nullptr);
		if (!rehookWait)
			LogIpc("HydraHook rehook wait was not created", GetLastError());
	}

	engine->IpcStateMap = mapping;
	engine->IpcStateView = view;
	engine->RehookEvent = rehookEvent;
	engine->RehookWait = rehookWait;
	engine->IpcGeneration.store(1, std::memory_order_release);
	HydraHookIpcPublish(engine, HydraHookIpcStateInitializing, HydraHookIpcShutdownOriginNone, 0, 0);
}

void HydraHookIpcPublish(PHYDRAHOOK_ENGINE engine, std::uint32_t state, std::uint32_t origin, std::uint32_t gameVersion,
                         std::uint32_t flags)
{
	if (!engine || !engine->IpcStateView)
		return;

	auto* status = static_cast<HydraHookIpcStatus*>(engine->IpcStateView);
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->ShutdownOrigin), static_cast<LONG>(origin));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->GameVersion), static_cast<LONG>(gameVersion));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->Generation),
	                    static_cast<LONG>(engine->IpcGeneration.load(std::memory_order_acquire)));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->Flags), static_cast<LONG>(flags));
	InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&status->LastTransitionTick64),
	                      static_cast<LONG64>(GetTickCount64()));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&status->State), static_cast<LONG>(state));
}

void HydraHookIpcPublishRunning(PHYDRAHOOK_ENGINE engine)
{
	if (!engine || !engine->IpcStateView)
		return;

	auto* status = static_cast<HydraHookIpcStatus*>(engine->IpcStateView);
	// Leave GameVersion alone. A Hooked announcement publishes that field, and writing it here can
	// replace the announced API after State has already become Hooked.
	InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&status->State),
	                           static_cast<LONG>(HydraHookIpcStateRunning),
	                           static_cast<LONG>(HydraHookIpcStateInitializing));
}

void HydraHookIpcArmRehookWait(PHYDRAHOOK_ENGINE engine)
{
	if (!engine)
		return;

	// Only the callback thread owns InCallback. A worker that stops during that window must not take it.
	const bool ownedByCallback =
		engine->RehookOwnerThread.load(std::memory_order_acquire) == GetCurrentThreadId();

	if (!engine->RehookWait || !engine->RehookEvent || engine->RehookDisabled.load(std::memory_order_acquire))
	{
		if (ownedByCallback)
			ReleaseOwnedRehookPhase(engine, HydraHookIpcPhaseIdle);
		return;
	}

	const std::int32_t observed = engine->RehookWaitPhase.load(std::memory_order_acquire);
	if (!ownedByCallback && CallbackOwnsPhase(observed))
	{
		// Publish the phase before registering. A signal that arrives while the phase is still
		// InCallback is consumed once and then dropped if leave() stores Idle first.
		std::int32_t owned = HydraHookIpcPhaseInCallback;
		const bool markedExternal =
			engine->RehookWaitPhase.compare_exchange_strong(owned, HydraHookIpcPhaseInCallbackExternal);
		if (!markedExternal)
		{
			if (owned != HydraHookIpcPhaseIdle)
				return;
			if (!engine->RehookWaitPhase.compare_exchange_strong(owned, HydraHookIpcPhaseArmed))
				return;
			if (engine->RehookDisabled.load(std::memory_order_acquire))
			{
				std::int32_t armed = HydraHookIpcPhaseArmed;
				engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
				return;
			}
		}
		else if (engine->RehookDisabled.load(std::memory_order_acquire))
		{
			std::int32_t external = HydraHookIpcPhaseInCallbackExternal;
			engine->RehookWaitPhase.compare_exchange_strong(external, HydraHookIpcPhaseInCallback);
			return;
		}

		ResetEvent(engine->RehookEvent);
		SetThreadpoolWait(engine->RehookWait, engine->RehookEvent, nullptr);
		if (engine->RehookDisabled.load(std::memory_order_acquire)
			&& SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr))
		{
			if (markedExternal)
			{
				std::int32_t external = HydraHookIpcPhaseInCallbackExternal;
				if (!engine->RehookWaitPhase.compare_exchange_strong(external, HydraHookIpcPhaseInCallback)
					&& external == HydraHookIpcPhaseArmed)
					engine->RehookWaitPhase.compare_exchange_strong(external, HydraHookIpcPhaseIdle);
			}
			else
			{
				std::int32_t armed = HydraHookIpcPhaseArmed;
				engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
			}
		}
		return;
	}

	if (!ownedByCallback)
	{
		std::int32_t expected = HydraHookIpcPhaseIdle;
		if (!engine->RehookWaitPhase.compare_exchange_strong(expected, HydraHookIpcPhaseArmed))
			return;

		if (engine->RehookDisabled.load(std::memory_order_acquire))
		{
			std::int32_t armed = HydraHookIpcPhaseArmed;
			engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
			return;
		}
	}

	ResetEvent(engine->RehookEvent);
	SetThreadpoolWait(engine->RehookWait, engine->RehookEvent, nullptr);

	if (engine->RehookDisabled.load(std::memory_order_acquire)
		&& SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr))
	{
		if (ownedByCallback)
			ReleaseOwnedRehookPhase(engine, HydraHookIpcPhaseIdle);
		else
		{
			std::int32_t armed = HydraHookIpcPhaseArmed;
			engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
		}
		return;
	}

	if (ownedByCallback)
		ReleaseOwnedRehookPhase(engine, HydraHookIpcPhaseArmed);
}

void HydraHookIpcDisarmRehookWait(PHYDRAHOOK_ENGINE engine)
{
	if (!engine || !engine->RehookWait)
		return;
	if (engine->RehookWaitPhase.load(std::memory_order_acquire) != HydraHookIpcPhaseArmed)
		return;

	if (!SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr))
		return;

	std::int32_t armed = HydraHookIpcPhaseArmed;
	engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
}

bool HydraHookIpcAbandonRehookWait(PHYDRAHOOK_ENGINE engine)
{
	if (!engine)
		return true;

	engine->RehookDisabled.store(true, std::memory_order_release);
	if (!engine->RehookWait)
		return true;

	// One snapshot decides. A second load can observe InCallback and skip the cancel
	// after this read already saw Armed, which lets destroy free a live callback.
	const std::int32_t phase = engine->RehookWaitPhase.load(std::memory_order_acquire);
	if (CallbackOwnsPhase(phase))
		return false;

	if (phase == HydraHookIpcPhaseArmed)
	{
		if (!SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr))
			return false;

		std::int32_t armed = HydraHookIpcPhaseArmed;
		engine->RehookWaitPhase.compare_exchange_strong(armed, HydraHookIpcPhaseIdle);
		if (CallbackOwnsPhase(engine->RehookWaitPhase.load(std::memory_order_acquire)))
			return false;
	}

	return true;
}

void HydraHookIpcClose(PHYDRAHOOK_ENGINE engine)
{
	if (!engine)
		return;

	if (engine->RehookWait)
	{
		SetThreadpoolWaitEx(engine->RehookWait, nullptr, nullptr, nullptr);
		CloseThreadpoolWait(engine->RehookWait);
		engine->RehookWait = nullptr;
	}
	if (engine->RehookEvent)
	{
		CloseHandle(engine->RehookEvent);
		engine->RehookEvent = nullptr;
	}
	if (engine->IpcStateView)
	{
		UnmapViewOfFile(engine->IpcStateView);
		engine->IpcStateView = nullptr;
	}
	if (engine->IpcStateMap)
	{
		CloseHandle(engine->IpcStateMap);
		engine->IpcStateMap = nullptr;
	}
}
