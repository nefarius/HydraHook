/**
 * @file Shutdown.h
 * @brief Internal shutdown origin and cleanup for HydraHook engine.
 *
 * Defines ShutdownOrigin enum and PerformShutdownCleanup for consolidated
 * pre-exit handling. Internal use only; not part of public API.
 *
 * @internal
 * @copyright MIT License (c) 2018-2026 Benjamin Höglinger-Stelzer
 */

#pragma once

#include "HydraHook/Engine/HydraHookCore.h"

/**
 * @brief Origin of the shutdown request; determines what is safe to call.
 */
enum class ShutdownOrigin
{
	ExitProcessHook,
	PostQuitMessageHook,
	FreeLibraryHook,
	DllMainProcessDetach,
	ManualUnhook
};

/**
 * @brief Performs pre-exit cleanup based on shutdown origin.
 *
 * PostQuitMessageHook keeps FreeLibrary interception for explicit eject.
 * For ExitProcessHook and PostQuitMessageHook: removes the other hook,
 * invokes EvtHydraHookGamePreExit, signals the engine thread, and waits
 * for it to finish. For FreeLibraryHook: removes ExitProcess and PostQuitMessage
 * hooks, invokes EvtHydraHookGamePreExit, signals and waits. For DllMainProcessDetach:
 * skips user callbacks and uses remove_nothrow (loader lock); optionally signals
 * and does a brief wait. For ManualUnhook (HydraHookEngineUnhook): skips
 * EvtHydraHookGamePreExit, signals the worker, which removes every hook itself and
 * exits without unloading the DLL, and waits for it.
 *
 * @param engine Engine instance to clean up.
 * @param origin Shutdown origin for decision making.
 */
void PerformShutdownCleanup(PHYDRAHOOK_ENGINE engine, ShutdownOrigin origin);
