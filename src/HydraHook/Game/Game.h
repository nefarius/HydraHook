/**
 * @file Game.h
 * @brief Main hook worker thread entry point.
 *
 * HydraHookMainThread runs in a dedicated thread, probing for Direct3D
 * and Core Audio APIs, then installing hooks and dispatching callbacks.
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

#include <Windows.h>
#include "HydraHook/Engine/HydraHookCore.h"

struct IDXGISwapChain;
struct ID3D12CommandQueue;
struct IUnknown;

// Only constructed by the D3D12 ResizeBuffers/ResizeBuffers1 dispatchers.
struct D3D12ResizePreExtension : HYDRAHOOK_EVT_PRE_EXTENSION
{
	bool Deferred = false;
};

// Track the live extension so the public deferral API never downcasts arbitrary input.
struct D3D12ResizeCallbackScope
{
	inline static thread_local D3D12ResizePreExtension* Current = nullptr;

	explicit D3D12ResizeCallbackScope(D3D12ResizePreExtension& extension) noexcept : previous(Current)
	{
		Current = &extension;
	}
	~D3D12ResizeCallbackScope() { Current = previous; }
	D3D12ResizeCallbackScope(const D3D12ResizeCallbackScope&) = delete;
	D3D12ResizeCallbackScope& operator=(const D3D12ResizeCallbackScope&) = delete;

private:
	D3D12ResizePreExtension* previous;
};

#ifndef HYDRAHOOK_NO_D3D12
inline thread_local bool g_suppressD3D12QueueCapture = false;

/** @brief Suppresses ExecuteCommandLists queue observation on this thread (readback, worker probes). */
struct ScopedSuppressD3D12QueueCapture
{
	bool previous;
	ScopedSuppressD3D12QueueCapture() noexcept : previous(g_suppressD3D12QueueCapture)
	{
		g_suppressD3D12QueueCapture = true;
	}
	~ScopedSuppressD3D12QueueCapture() { g_suppressD3D12QueueCapture = previous; }
	ScopedSuppressD3D12QueueCapture(const ScopedSuppressD3D12QueueCapture&) = delete;
	ScopedSuppressD3D12QueueCapture& operator=(const ScopedSuppressD3D12QueueCapture&) = delete;
};
#endif

ID3D12CommandQueue* GetUniformD3D12PresentQueue(UINT bufferCount, IUnknown* const* presentQueues);

/**
 * @brief Returns the D3D12 command queue associated with a swap chain.
 *
 * Checks the recorded association, then the current back buffer's queue on a supported DXGI
 * build, then the device map filled by the ExecuteCommandLists hook.
 *
 * @param pSwapChain The swap chain to query. May be null.
 * @param requireVerifiedQueue Only accept an exact association for the current back buffer.
 * @return The command queue with AddRef, or nullptr if it is not captured or @p pSwapChain is null.
 */
ID3D12CommandQueue* GetD3D12CommandQueueForSwapChain(IDXGISwapChain* pSwapChain, bool requireVerifiedQueue = false);

/**
 * @brief Main hook worker thread; probes and hooks render and audio APIs.
 *
 * Installs the configured hooks, waits for cancellation, then uninstalls them.
 * The worker does not own the unload. When the host calls FreeLibrary, that
 * hook runs cleanup and its caller exits with FreeLibraryAndExitThread, while
 * the worker exits with ExitThread. Manual unhook and thread quit also use
 * ExitThread so the host keeps its original load reference for recovery.
 *
 * @param Params PHYDRAHOOK_ENGINE cast to LPVOID.
 * @return Thread exit code. The thread does not return to its caller.
 */
DWORD WINAPI HydraHookMainThread(LPVOID Params);
