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

#include "Capture.h"
#include "Overlay.h"
#include "Perception.h"

#include <HydraHook/Engine/HydraHookDirect3D11.h>
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#include <HydraHook/Engine/HydraHookCore.h>

#include <opencv2/core.hpp>

#include "../common/RgbReadback.h"
#include "../common/OverlayDrawStats.h"
#include <wrl/client.h>

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>

#include <dxgi1_4.h>

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <new>
#include <optional>
#include <thread>

#ifdef _WIN64
#include <imgui_impl_dx12.h>
#endif

static constexpr UINT CAPTURE_NUM_BUFFERS = 2;
#ifdef _WIN64
static constexpr UINT D3D12_SRV_HEAP_SIZE = 64;
#endif

using Microsoft::WRL::ComPtr;
using hydrahook::samples::OverlayDrawResult;
using ReadbackClock = std::chrono::steady_clock;

// All per-engine runtime state of this sample. Lives in the engine's custom context memory:
// allocated and constructed in Capture_SetupCallbacks, destroyed in Capture_PostUnhook.
struct OpenCVContext
{
	struct D3D11State
	{
		ID3D11Texture2D* staging[CAPTURE_NUM_BUFFERS] = {};
		ID3D11Query* query[CAPTURE_NUM_BUFFERS] = {};
		UINT captureWidth = 0;
		UINT captureHeight = 0;
		UINT frameCounter = 0;
		ID3D11RenderTargetView* mainRTV = nullptr;
		bool imguiInitialized = false;
	};

	struct D3D12State
	{
		hydrahook::samples::OverlayDrawStats draws{"OpenCV"};
		bool initialized = false;
		bool resizeDeferred = false;
		bool fenceSignalFailed = false;
		IDXGISwapChain* chain = nullptr; // Identity only. Never dereferenced or retained.
		HWND window = nullptr;
		bool resizeInProgress = false;
		bool rebuildAfterResize = false;
		ID3D12Device* pDevice = nullptr;
		ID3D12CommandQueue* pCommandQueue = nullptr;
		ID3D12CommandAllocator* pCommandAllocator = nullptr;
		ID3D12GraphicsCommandList* pCommandList = nullptr;
		ID3D12Fence* pFence = nullptr;
		HANDLE hFenceEvent = nullptr;
		UINT64 fenceLastSignaledValue = 0;
		ID3D12DescriptorHeap* pRtvDescHeap = nullptr;
		D3D12_CPU_DESCRIPTOR_HANDLE renderTarget{};
		bool imguiInitialized = false;
		ID3D12DescriptorHeap* pSrvDescHeap = nullptr;
		UINT srvDescriptorIncrement = 0;
		UINT srvDescriptorCount = 0;
	};

	// Frame hand-off from the render thread to the worker.
	struct Pending
	{
		std::condition_variable_any cv;
		std::timed_mutex mutex;
		cv::Mat d3d11Frame;
		ComPtr<ID3D12CommandQueue> readbackRequest;
		D3D12_RESOURCE_DESC sourceDesc{};
		PHYDRAHOOK_D3D12_READBACK readback = nullptr;
		UINT64 generation = 0;
		bool readbackFailed = false;
		ReadbackClock::time_point retryCreate{};
		ReadbackClock::time_point retryPoll{};
		// Only retain the overlay back buffer while its GPU submission is pending.
		ComPtr<ID3D12Resource> overlaySource;
		ComPtr<ID3D12Fence> overlayFence;
		UINT64 overlayFenceValue = 0;
	};

	std::mutex resultsMutex;
	PerceptionResults results;
	bool resultsFromD3D12 = false;
	PerceptionState perception;

	std::atomic<bool> workerRunning{ false };
	std::atomic<bool> shutdownDone{ false };
	std::thread workerThread;

	// In-flight Present callbacks hold this across ImGui use.
	std::mutex renderMutex;

	std::atomic<bool> showOverlay{ true };
	KeyToggle overlayToggle;
	HWND inputHookWindow = nullptr;
	ReadbackClock::time_point nextInputHookAttempt{};

	D3D11State d3d11;
	D3D12State d3d12;
	Pending pending;
};

static_assert(alignof(OpenCVContext) <= alignof(std::max_align_t),
	"malloc-backed engine context cannot satisfy this alignment");

struct RenderGate
{
	std::unique_lock<std::mutex> lock;
	bool allow;

	explicit RenderGate(OpenCVContext& ctx)
		: lock(ctx.renderMutex)
		, allow(!ctx.shutdownDone.load(std::memory_order_relaxed))
	{
	}
};

// The engine hands out a zeroed block. `state` sits in front of the context so that
// Capture_SetupCallbacks and Capture_PreUnhook can agree on who wins before OpenCVContext is
// constructed. Only `ctx` is ever constructed or destroyed; `state` is a zero-initialized atomic.
enum ContextState : int
{
	ContextUninitialized = 0, // Allocated by the engine, nothing constructed.
	ContextInitializing = 1,  // Setup is constructing the context and starting the worker.
	ContextReady = 2,         // ctx is constructed (it may have been stopped, see shutdownDone).
	ContextAborted = 3        // Unhook began before setup; nothing was constructed.
};

struct ContextBlock
{
	std::atomic<int> state;
	OpenCVContext ctx;
};

static_assert(alignof(ContextBlock) <= alignof(std::max_align_t),
	"malloc-backed engine context cannot satisfy this alignment");

static ContextBlock* BlockFromEngine(PHYDRAHOOK_ENGINE Engine)
{
	return static_cast<ContextBlock*>(HydraHookEngineGetCustomContext(Engine));
}

// The block is published before the context is constructed; callbacks must not touch it until then.
static OpenCVContext* ReadyContext(void* raw)
{
	if (!raw)
		return nullptr;
	auto* block = static_cast<ContextBlock*>(raw);
	return block->state.load(std::memory_order_acquire) == ContextReady ? &block->ctx : nullptr;
}

static OpenCVContext* ContextFromExtension(PHYDRAHOOK_EVT_PRE_EXTENSION Extension)
{
	return ReadyContext(Extension ? Extension->Context : nullptr);
}

static OpenCVContext* ContextFromExtension(PHYDRAHOOK_EVT_POST_EXTENSION Extension)
{
	return ReadyContext(Extension ? Extension->Context : nullptr);
}
static bool D3D11_CreateCaptureResources(OpenCVContext& ctx, ID3D11Device* pDevice, UINT width, UINT height);
static void D3D11_ReleaseCaptureResources(OpenCVContext& ctx);
static void D3D12_CleanupOverlayResources(OpenCVContext& ctx);
static void D3D12_CleanupInitResources(OpenCVContext& ctx);
static bool D3D12_WaitForGpu(OpenCVContext& ctx, DWORD timeoutMs);
static bool D3D12_CloseReadback(OpenCVContext& ctx, DWORD timeoutMs,
	std::chrono::milliseconds pollWait = std::chrono::milliseconds::zero());

static void EvtHydraHookD3D11PrePresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, PHYDRAHOOK_EVT_PRE_EXTENSION Extension);
static void EvtHydraHookD3D11PreResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, PHYDRAHOOK_EVT_PRE_EXTENSION Extension);
static void EvtHydraHookD3D11PostResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, PHYDRAHOOK_EVT_POST_EXTENSION Extension);
static void EvtHydraHookD3D12PrePresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, PHYDRAHOOK_EVT_PRE_EXTENSION Extension);
static void EvtHydraHookD3D12PreResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, PHYDRAHOOK_EVT_PRE_EXTENSION Extension);
static void EvtHydraHookD3D12PostResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, PHYDRAHOOK_EVT_POST_EXTENSION Extension);

static void Capture_GetResults(OpenCVContext& ctx, PerceptionResults& out)
{
	std::lock_guard<std::mutex> lock(ctx.resultsMutex);
	out = ctx.results;
}

static void Capture_TryHookWindow(OpenCVContext& ctx, HWND window)
{
	const auto now = ReadbackClock::now();
	if (!window || ctx.inputHookWindow == window || now < ctx.nextInputHookAttempt)
		return;
	if (Overlay_HookWindowProc(window))
		ctx.inputHookWindow = window;
	else
		ctx.nextInputHookAttempt = now + std::chrono::milliseconds(100);
}

static bool Capture_DrainWindowHook(OpenCVContext& ctx)
{
	if (!Overlay_UnhookWindowProc())
		return false;
	ctx.inputHookWindow = nullptr;
	ctx.nextInputHookAttempt = {};
	return true;
}

static void WorkerThreadProc(OpenCVContext* ctx)
{
	using namespace std::chrono_literals;
	auto& pending = ctx->pending;

	while (ctx->workerRunning)
	{
		cv::Mat frame;
		hydrahook::samples::ReadbackFrame readback;
		std::optional<UINT64> frameGeneration;
		{
			std::unique_lock lock(pending.mutex);
			pending.cv.wait(lock, [&]
			{
				return !ctx->workerRunning || !pending.d3d11Frame.empty() ||
					pending.readback || pending.readbackRequest || pending.overlaySource;
			});
			if (!ctx->workerRunning)
				break;

			if (pending.overlaySource && pending.overlayFence->GetCompletedValue() >= pending.overlayFenceValue)
			{
				pending.overlaySource.Reset();
				pending.overlayFence.Reset();
			}
			if (!pending.d3d11Frame.empty())
				frame = std::move(pending.d3d11Frame);
			else if (pending.readbackRequest && ReadbackClock::now() >= pending.retryCreate)
			{
				const auto queue = pending.readbackRequest;
				const auto desc = pending.sourceDesc;
				const auto generation = pending.generation;
				lock.unlock();
				PHYDRAHOOK_D3D12_READBACK candidate = nullptr;
				const HRESULT hr = HydraHookD3D12ReadbackCreate(queue.Get(), &desc, &candidate);
				lock.lock();
				if (generation != pending.generation || !ctx->workerRunning)
				{
					lock.unlock();
					HydraHookD3D12ReadbackDestroy(&candidate, 0);
					continue;
				}
				if (hr == E_OUTOFMEMORY)
					pending.retryCreate = ReadbackClock::now() + 250ms;
				else
				{
					pending.readbackRequest.Reset();
					pending.readback = candidate;
					pending.readbackFailed = FAILED(hr);
					if (FAILED(hr))
						HydraHookEngineLogError("HydraHook-OpenCV: D3D12 readback creation failed (0x%08X)", static_cast<unsigned>(hr));
				}
				continue;
			}
			else
			{
				if (pending.readback && pending.readbackFailed)
					HydraHookD3D12ReadbackDestroy(&pending.readback, 0);
				else if (pending.readback && ReadbackClock::now() >= pending.retryPoll)
				{
					const HRESULT hr = HydraHookD3D12ReadbackTryReadLatest(pending.readback, &readback);
					if (hr == S_OK)
						frameGeneration = pending.generation;
					else if (hr == E_OUTOFMEMORY)
						pending.retryPoll = ReadbackClock::now() + 100ms;
					else if (FAILED(hr))
					{
						pending.readbackFailed = true;
						HydraHookEngineLogError("HydraHook-OpenCV: D3D12 readback failed (0x%08X)", static_cast<unsigned>(hr));
					}
				}
				if (!readback.Pixels)
				{
					pending.cv.wait_for(lock, 4ms);
					continue;
				}
			}
		}
		if (frameGeneration)
		{
			try
			{
				frame.create(static_cast<int>(readback.Height), static_cast<int>(readback.Width), CV_8UC3);
				hydrahook::samples::CopyRgb8(readback, frame.data, frame.step[0], true);
			}
			catch (const std::bad_alloc&)
			{
				frame.release();
			}
			catch (const cv::Exception&)
			{
				frame.release();
			}
			if (frame.empty())
			{
				std::lock_guard lock(pending.mutex);
				if (*frameGeneration == pending.generation)
					pending.retryPoll = ReadbackClock::now() + 100ms;
				continue;
			}
		}
		if (frame.empty())
			continue;

		PerceptionResults out;
		RunPerceptionPipeline(ctx->perception, frame, out);
		std::unique_lock lock(pending.mutex, std::defer_lock);
		if (frameGeneration)
		{
			lock.lock();
			if (*frameGeneration != pending.generation)
				continue;
		}
		std::lock_guard resultsLock(ctx->resultsMutex);
		ctx->results = std::move(out);
		ctx->resultsFromD3D12 = frameGeneration.has_value();
	}
}

static bool Capture_TryFinalize(PHYDRAHOOK_ENGINE EngineHandle);
static bool Capture_Revive(ContextBlock& block);

// Claims an unconstructed block (fresh or aborted by pre-unhook), constructs the context in
// place and starts the worker. Returns false when pre-unhook got there first or setup is
// already running.
static bool Capture_StartContext(ContextBlock& block)
{
	int expected = ContextUninitialized;
	if (!block.state.compare_exchange_strong(expected, ContextInitializing, std::memory_order_acq_rel))
	{
		expected = ContextAborted;
		if (!block.state.compare_exchange_strong(expected, ContextInitializing, std::memory_order_acq_rel))
			return false;
	}

	// Placement new: the context has non-trivial members.
	new (&block.ctx) OpenCVContext();
	block.ctx.workerRunning = true;
	block.ctx.workerThread = std::thread(WorkerThreadProc, &block.ctx);
	block.state.store(ContextReady, std::memory_order_release);
	return true;
}

void Capture_SetupCallbacks(PHYDRAHOOK_ENGINE EngineHandle, HYDRAHOOK_D3D_VERSION GameVersion)
{
	HydraHookEngineLogInfo("HydraHook-OpenCV: Loading");

	if (GameVersion != HydraHookDirect3DVersion11 && GameVersion != HydraHookDirect3DVersion12)
	{
		HydraHookEngineLogInfo("HydraHook-OpenCV: Unsupported D3D version, no callbacks registered");
		return;
	}

	// Announcements for different renderers can overlap on different render threads. The lock
	// only serializes this function; it holds no state.
	static std::mutex setupMutex;
	std::lock_guard<std::mutex> setupLock(setupMutex);

	// Each renderer is announced separately and may be announced more than once, so a live
	// context is reused. A stopped one (earlier unhook) is replaced, but only once nothing can
	// still reference it.
	ContextBlock* block = BlockFromEngine(EngineHandle);
	if (!block)
	{
		PVOID memory = nullptr;
		if (HydraHookEngineAllocCustomContext(EngineHandle, &memory, sizeof(ContextBlock)) != HYDRAHOOK_ERROR_NONE || !memory)
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Failed to allocate custom context");
			return;
		}
		block = static_cast<ContextBlock*>(memory);
	}

	if (block->state.load(std::memory_order_acquire) != ContextReady)
	{
		// Fresh or aborted block (pre-unhook can win the race against setup). Nothing is
		// constructed in it, and it is never freed here: another thread may still hold the pointer.
		if (!Capture_StartContext(*block))
		{
			HydraHookEngineLogWarning("HydraHook-OpenCV: unhook started during setup; capture stays inactive");
			return;
		}
	}
	else if (block->ctx.shutdownDone.load())
	{
		// Retained after an unconfirmed unhook. Callbacks are live again after a rehook and may
		// already hold this context, so it is revived in place and never destroyed here.
		if (!Capture_Revive(*block))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: previous context could not be released yet; capture stays inactive");
			return;
		}
	}

	switch (GameVersion)
	{
	case HydraHookDirect3DVersion11:
	{
		HYDRAHOOK_D3D11_EVENT_CALLBACKS d3d11;
		HYDRAHOOK_D3D11_EVENT_CALLBACKS_INIT(&d3d11);
		d3d11.EvtHydraHookD3D11PrePresent = EvtHydraHookD3D11PrePresent;
		d3d11.EvtHydraHookD3D11PreResizeBuffers = EvtHydraHookD3D11PreResizeBuffers;
		d3d11.EvtHydraHookD3D11PostResizeBuffers = EvtHydraHookD3D11PostResizeBuffers;
		HydraHookEngineSetD3D11EventCallbacks(EngineHandle, &d3d11);
		break;
	}
	case HydraHookDirect3DVersion12:
	{
		HYDRAHOOK_D3D12_EVENT_CALLBACKS d3d12;
		HYDRAHOOK_D3D12_EVENT_CALLBACKS_INIT(&d3d12);
		d3d12.EvtHydraHookD3D12PrePresent = EvtHydraHookD3D12PrePresent;
		d3d12.EvtHydraHookD3D12PreResizeBuffers = EvtHydraHookD3D12PreResizeBuffers;
		d3d12.EvtHydraHookD3D12PostResizeBuffers = EvtHydraHookD3D12PostResizeBuffers;
		HydraHookEngineSetD3D12EventCallbacks(EngineHandle, &d3d12);
		break;
	}
	default:
		break;
	}
}

// Stops the worker and makes later render callbacks skip their work. The context stays
// allocated: Present callbacks that were already running may still reference it.
void Capture_PreUnhook(PHYDRAHOOK_ENGINE EngineHandle)
{
	ContextBlock* block = BlockFromEngine(EngineHandle);
	if (!block)
		return;

	// Setup may still be between allocation and construction. Either mark the block aborted so
	// setup never starts a worker, or wait for setup to finish so there is a worker to stop.
	int state = block->state.load(std::memory_order_acquire);
	if (state == ContextUninitialized
		&& block->state.compare_exchange_strong(state, ContextAborted, std::memory_order_acq_rel))
		return;
	while (block->state.load(std::memory_order_acquire) == ContextInitializing)
		std::this_thread::yield();
	if (block->state.load(std::memory_order_acquire) != ContextReady)
		return;

	OpenCVContext* ctx = &block->ctx;
	if (ctx->shutdownDone.exchange(true))
		return;

	ctx->workerRunning = false;
	{
		std::lock_guard lock(ctx->pending.mutex);
		ctx->pending.d3d11Frame.release();
	}
	ctx->pending.cv.notify_all();
	if (ctx->workerThread.joinable())
		ctx->workerThread.join();
}

// Shuts down the window hook, ImGui and every GPU resource of a stopped context. The caller
// holds renderMutex. Returns false, leaving everything allocated, when the window hook has not
// drained, the GPU is not idle or D3D12 resources remain.
static bool Capture_ReleaseResourcesLocked(OpenCVContext& ctx)
{
	const bool windowDrained = Capture_DrainWindowHook(ctx);
	const bool gpuIdle = D3D12_WaitForGpu(ctx, 2000) && D3D12_CloseReadback(ctx, 2000);
	if (!windowDrained || !gpuIdle)
	{
		HydraHookEngineLogError(
			"HydraHook-OpenCV: leaving ImGui and GPU resources allocated (window drain %d, gpu idle %d)",
			windowDrained ? 1 : 0,
			gpuIdle ? 1 : 0);
		return false;
	}

	if (ctx.d3d11.imguiInitialized)
	{
		ImGui_ImplDX11_Shutdown();
		ctx.d3d11.imguiInitialized = false;
	}
#ifdef _WIN64
	if (ctx.d3d12.imguiInitialized)
	{
		ImGui_ImplDX12_Shutdown();
		ctx.d3d12.imguiInitialized = false;
	}
#endif
	if (ImGui::GetCurrentContext())
	{
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
	}
	ctx.d3d12.initialized = false;
	if (ctx.d3d11.mainRTV)
	{
		ctx.d3d11.mainRTV->Release();
		ctx.d3d11.mainRTV = nullptr;
	}
	D3D11_ReleaseCaptureResources(ctx);
	D3D12_CleanupInitResources(ctx);

	return true;
}

// Brings a stopped, retained context back to life without destroying it: render callbacks that
// obtained the pointer after a rehook only ever wait on renderMutex and then see a clean context.
static bool Capture_Revive(ContextBlock& block)
{
	OpenCVContext& ctx = block.ctx;
	std::lock_guard<std::mutex> lock(ctx.renderMutex);
	if (!ctx.shutdownDone.load())
		return true;
	if (!Capture_ReleaseResourcesLocked(ctx))
		return false;

	ctx.workerRunning = true;
	ctx.workerThread = std::thread(WorkerThreadProc, &ctx);
	ctx.shutdownDone.store(false);
	return true;
}
// Stops the worker, then frees ImGui, GPU resources and the context. That needs all of: the
// engine's callback drain completed, the window hook drained and the GPU idle. Otherwise
// everything stays allocated (a later setup retries, and the engine frees the memory when it
// is destroyed). Returns true when no context remains.
static bool Capture_TryFinalize(PHYDRAHOOK_ENGINE EngineHandle)
{
	ContextBlock* block = BlockFromEngine(EngineHandle);
	if (!block)
		return true;

	Capture_PreUnhook(EngineHandle); // No-op when it already ran.

	const int state = block->state.load(std::memory_order_acquire);
	if (state == ContextInitializing)
		return false;
	if (state != ContextReady)
	{
		// Nothing was constructed. Setup may still be running on another thread with this
		// pointer, so the block stays allocated; the engine frees it on destroy.
		return true;
	}

	if (!HydraHookEngineAreCallbacksDrained(EngineHandle))
	{
		HydraHookEngineLogError("HydraHook-OpenCV: render callbacks did not drain; keeping context alive");
		return false;
	}

	OpenCVContext* ctx = &block->ctx;
	{
		std::lock_guard<std::mutex> lock(ctx->renderMutex);
		if (!Capture_ReleaseResourcesLocked(*ctx))
			return false;
	}

	ctx->~OpenCVContext();
	HydraHookEngineFreeCustomContext(EngineHandle);
	return true;
}

// Runs after the hooks are removed and the callbacks drained (or the drain timed out).
void Capture_PostUnhook(PHYDRAHOOK_ENGINE EngineHandle)
{
	Capture_TryFinalize(EngineHandle);
}
#pragma region D3D11

static bool D3D11_CreateCaptureResources(OpenCVContext& ctx, ID3D11Device* pDevice, UINT width, UINT height)
{
	auto& d = ctx.d3d11;

	D3D11_TEXTURE2D_DESC td = {};
	td.Width = width;
	td.Height = height;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.SampleDesc.Quality = 0;
	td.Usage = D3D11_USAGE_STAGING;
	td.BindFlags = 0;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

	D3D11_QUERY_DESC qd = {};
	qd.Query = D3D11_QUERY_EVENT;
	qd.MiscFlags = 0;

	for (UINT i = 0; i < CAPTURE_NUM_BUFFERS; i++)
	{
		if (d.staging[i])
		{
			d.staging[i]->Release();
			d.staging[i] = nullptr;
		}
		if (d.query[i])
		{
			d.query[i]->Release();
			d.query[i] = nullptr;
		}
		HRESULT hrTex = pDevice->CreateTexture2D(&td, nullptr, &d.staging[i]);
		HRESULT hrQuery = pDevice->CreateQuery(&qd, &d.query[i]);
		if (FAILED(hrTex) || !d.staging[i] || FAILED(hrQuery) || !d.query[i])
		{
			HydraHookEngineLogError("HydraHook-OpenCV: D3D11 CreateTexture2D/CreateQuery failed (hrTex=0x%08X, hrQuery=0x%08X)", (unsigned)hrTex, (unsigned)hrQuery);
			D3D11_ReleaseCaptureResources(ctx);
			return false;
		}
	}
	d.captureWidth = width;
	d.captureHeight = height;
	return true;
}

static void D3D11_ReleaseCaptureResources(OpenCVContext& ctx)
{
	auto& d = ctx.d3d11;
	for (UINT i = 0; i < CAPTURE_NUM_BUFFERS; i++)
	{
		if (d.staging[i]) { d.staging[i]->Release(); d.staging[i] = nullptr; }
		if (d.query[i]) { d.query[i]->Release(); d.query[i] = nullptr; }
	}
	d.captureWidth = 0;
	d.captureHeight = 0;
}

static void EvtHydraHookD3D11PrePresent(
	IDXGISwapChain* pSwapChain,
	UINT SyncInterval,
	UINT Flags,
	PHYDRAHOOK_EVT_PRE_EXTENSION Extension
)
{
	(void)SyncInterval;
	(void)Flags;

	OpenCVContext* pCtx = ContextFromExtension(Extension);
	if (!pCtx)
		return;
	OpenCVContext& ctx = *pCtx;
	auto& d = ctx.d3d11;

	RenderGate gate(ctx);
	if (!gate.allow)
		return;

	ID3D11Device* pDevice = nullptr;
	ID3D11DeviceContext* pContext = nullptr;
	if (FAILED(D3D11_DEVICE_IMMEDIATE_CONTEXT_FROM_SWAPCHAIN(pSwapChain, &pDevice, &pContext)))
	{
		HydraHookEngineLogError("HydraHook-OpenCV: Couldn't get D3D11 device/context from swapchain");
		return;
	}

	ID3D11Texture2D* pBackBuffer = nullptr;
	if (FAILED(D3D11_BACKBUFFER_FROM_SWAPCHAIN(pSwapChain, &pBackBuffer)))
	{
		pDevice->Release();
		pContext->Release();
		return;
	}

	DXGI_SWAP_CHAIN_DESC sd = {};
	pSwapChain->GetDesc(&sd);
	const UINT width = sd.BufferDesc.Width;
	const UINT height = sd.BufferDesc.Height;

	if (!d.imguiInitialized)
	{
		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGui::StyleColorsDark();
		ImGui_ImplWin32_Init(sd.OutputWindow);
		ImGui_ImplDX11_Init(pDevice, pContext);
		d.imguiInitialized = true;
		HydraHookEngineLogInfo("HydraHook-OpenCV: ImGui D3D11 initialized");
	}
	Capture_TryHookWindow(ctx, sd.OutputWindow);

	if (d.captureWidth != width || d.captureHeight != height)
	{
		if (!D3D11_CreateCaptureResources(ctx, pDevice, width, height))
		{
			pBackBuffer->Release();
			pDevice->Release();
			pContext->Release();
			return;
		}
	}

	if (d.mainRTV)
	{
		d.mainRTV->Release();
		d.mainRTV = nullptr;
	}
	HRESULT hr = pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &d.mainRTV);
	if (FAILED(hr) || !d.mainRTV)
	{
		pBackBuffer->Release();
		pDevice->Release();
		pContext->Release();
		return;
	}

	const UINT bufIdx = d.frameCounter % CAPTURE_NUM_BUFFERS;
	pContext->CopyResource(d.staging[bufIdx], pBackBuffer);
	pContext->End(d.query[bufIdx]);

	if (d.frameCounter >= 1)
	{
		const UINT prevIdx = (d.frameCounter - 1) % CAPTURE_NUM_BUFFERS;
		/* Non-blocking: GetData returns S_FALSE if GPU not ready. Blocking would freeze the display. */
		if (pContext->GetData(d.query[prevIdx], nullptr, 0, 0) == S_OK)
		{
			D3D11_MAPPED_SUBRESOURCE mapped = {};
			if (SUCCEEDED(pContext->Map(d.staging[prevIdx], 0, D3D11_MAP_READ, 0, &mapped)))
			{
				cv::Mat frame;
				frame.create((int)height, (int)width, CV_8UC3);
				const UINT rp = mapped.RowPitch;
				for (UINT y = 0; y < height; y++)
				{
					const uint8_t* src = (const uint8_t*)mapped.pData + y * rp;
					uint8_t* dst = frame.ptr((int)y);
					for (UINT x = 0; x < width; x++)
					{
						dst[x * 3 + 0] = src[x * 4 + 2];
						dst[x * 3 + 1] = src[x * 4 + 1];
						dst[x * 3 + 2] = src[x * 4 + 0];
					}
				}
				pContext->Unmap(d.staging[prevIdx], 0);
				{
					std::lock_guard lock(ctx.pending.mutex);
					ctx.pending.d3d11Frame = frame;
				}
				ctx.pending.cv.notify_one();
			}
		}
	}
	d.frameCounter++;

	pBackBuffer->Release();

	pContext->OMSetRenderTargets(1, &d.mainRTV, nullptr);

	bool showOverlay = ctx.showOverlay;
	Overlay_ToggleState(ctx.overlayToggle, VK_F12, showOverlay);
	ctx.showOverlay = showOverlay;

	if (ctx.showOverlay)
	{
		ImGui_ImplDX11_NewFrame();
		ImGui_ImplWin32_NewFrame();
		ImGui::NewFrame();

		PerceptionResults res;
		Capture_GetResults(ctx, res);
		Overlay_Render((float)width, (float)height, res);
		Overlay_DrawDebugHUD(res);

		ImGui::Render();
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
	}

	pContext->Release();
	pDevice->Release();
}

static void EvtHydraHookD3D11PreResizeBuffers(
	IDXGISwapChain* pSwapChain,
	UINT BufferCount,
	UINT Width,
	UINT Height,
	DXGI_FORMAT NewFormat,
	UINT SwapChainFlags,
	PHYDRAHOOK_EVT_PRE_EXTENSION Extension
)
{
	(void)pSwapChain;
	(void)BufferCount;
	(void)Width;
	(void)Height;
	(void)NewFormat;
	(void)SwapChainFlags;

	OpenCVContext* pCtx = ContextFromExtension(Extension);
	if (!pCtx)
		return;
	OpenCVContext& ctx = *pCtx;

	RenderGate gate(ctx);
	if (!gate.allow)
		return;

	if (ctx.d3d11.mainRTV)
	{
		ctx.d3d11.mainRTV->Release();
		ctx.d3d11.mainRTV = nullptr;
	}
	D3D11_ReleaseCaptureResources(ctx);
}

static void EvtHydraHookD3D11PostResizeBuffers(
	IDXGISwapChain* pSwapChain,
	UINT BufferCount,
	UINT Width,
	UINT Height,
	DXGI_FORMAT NewFormat,
	UINT SwapChainFlags,
	PHYDRAHOOK_EVT_POST_EXTENSION Extension
)
{
	(void)pSwapChain;
	(void)BufferCount;
	(void)Width;
	(void)Height;
	(void)NewFormat;
	(void)SwapChainFlags;
	(void)Extension;
}

#pragma endregion

#pragma region D3D12

static void D3D12_CleanupOverlayResources(OpenCVContext& ctx)
{
	auto& d = ctx.d3d12;
	if (d.pRtvDescHeap)
	{
		d.pRtvDescHeap->Release();
		d.pRtvDescHeap = nullptr;
	}
}

static bool D3D12_CloseReadback(OpenCVContext& ctx, DWORD timeoutMs, std::chrono::milliseconds pollWait)
{
	auto& pending = ctx.pending;
	std::unique_lock lock(pending.mutex, std::defer_lock);
	if (timeoutMs == 0)
	{
		const bool acquired = pollWait == std::chrono::milliseconds::zero()
			? lock.try_lock() : lock.try_lock_for(pollWait);
		if (!acquired)
			return false;
	}
	else
		lock.lock();

	if (FAILED(HydraHookD3D12ReadbackDestroy(&pending.readback, timeoutMs)))
		return false;
	++pending.generation;
	pending.readbackRequest.Reset();
	pending.readbackFailed = false;
	pending.retryCreate = {};
	pending.retryPoll = {};
	// The caller has already drained overlay work.
	pending.overlaySource.Reset();
	pending.overlayFence.Reset();
	std::lock_guard resultsLock(ctx.resultsMutex);
	if (ctx.resultsFromD3D12)
	{
		ctx.results = {};
		ctx.resultsFromD3D12 = false;
	}
	return true;
}

static bool D3D12_SignalOverlay(OpenCVContext::D3D12State& d)
{
	const UINT64 next = d.fenceLastSignaledValue + 1;
	d.fenceSignalFailed = FAILED(d.pCommandQueue->Signal(d.pFence, next));
	if (!d.fenceSignalFailed)
		d.fenceLastSignaledValue = next;
	return !d.fenceSignalFailed;
}

static bool D3D12_WaitForGpu(OpenCVContext& ctx, DWORD timeoutMs)
{
	auto& d = ctx.d3d12;
	if (!d.pFence || !d.hFenceEvent)
		return true;
	if (d.fenceSignalFailed && !D3D12_SignalOverlay(d))
		return d.pFence->GetCompletedValue() == UINT64_MAX;
	if (d.fenceLastSignaledValue == 0)
		return true;

	const UINT64 fence = d.fenceLastSignaledValue;
	const UINT64 completed = d.pFence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return true;
	if (completed >= fence)
		return true;
	if (!timeoutMs)
		return false;
	if (FAILED(d.pFence->SetEventOnCompletion(fence, d.hFenceEvent)))
	{
		const UINT64 afterFail = d.pFence->GetCompletedValue();
		return afterFail >= fence;
	}

	const DWORD wait = WaitForSingleObject(d.hFenceEvent, timeoutMs);
	const UINT64 after = d.pFence->GetCompletedValue();
	return after == UINT64_MAX || (wait == WAIT_OBJECT_0 && after >= fence);
}

static void D3D12_CleanupInitResources(OpenCVContext& ctx)
{
	auto& d = ctx.d3d12;
#ifdef _WIN64
	if (d.imguiInitialized)
	{
		ImGui_ImplDX12_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		d.imguiInitialized = false;
	}
#endif
	D3D12_CleanupOverlayResources(ctx);
	if (d.pSrvDescHeap) { d.pSrvDescHeap->Release(); d.pSrvDescHeap = nullptr; }
	if (d.hFenceEvent) { CloseHandle(d.hFenceEvent); d.hFenceEvent = nullptr; }
	if (d.pFence) { d.pFence->Release(); d.pFence = nullptr; }
	d.fenceLastSignaledValue = 0;
	d.resizeDeferred = false;
	d.resizeInProgress = false;
	d.rebuildAfterResize = false;
	d.fenceSignalFailed = false;
	d.initialized = false;
	d.chain = nullptr;
	d.window = nullptr;
	d.srvDescriptorCount = 0;
	if (d.pCommandList) { d.pCommandList->Release(); d.pCommandList = nullptr; }
	if (d.pCommandAllocator) { d.pCommandAllocator->Release(); d.pCommandAllocator = nullptr; }
	if (d.pCommandQueue) { d.pCommandQueue->Release(); d.pCommandQueue = nullptr; }
	if (d.pDevice) { d.pDevice->Release(); d.pDevice = nullptr; }
}

static bool D3D12_CreateCommandList(OpenCVContext::D3D12State& d)
{
	ComPtr<ID3D12GraphicsCommandList> list;
	if (FAILED(d.pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.pCommandAllocator,
		nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close()))
		return false;
	d.pCommandList = list.Detach();
	return true;
}

#ifdef _WIN64
static void D3D12_SrvDescriptorAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu, D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu)
{
	auto* ctx = static_cast<OpenCVContext*>(info->UserData);
	if (!ctx)
	{
		*out_cpu = {};
		*out_gpu = {};
		return;
	}
	auto& d = ctx->d3d12;
	if (d.srvDescriptorCount >= D3D12_SRV_HEAP_SIZE)
	{
		HydraHookEngineLogError("HydraHook-OpenCV: D3D12_SrvDescriptorAlloc descriptor exhaustion (count=%u, heap_size=%u)", (unsigned)d.srvDescriptorCount, (unsigned)D3D12_SRV_HEAP_SIZE);
		*out_cpu = {};
		*out_gpu = {};
		return;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = d.pSrvDescHeap->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE gpu = d.pSrvDescHeap->GetGPUDescriptorHandleForHeapStart();
	cpu.ptr += d.srvDescriptorCount * d.srvDescriptorIncrement;
	gpu.ptr += d.srvDescriptorCount * d.srvDescriptorIncrement;
	d.srvDescriptorCount++;
	*out_cpu = cpu;
	*out_gpu = gpu;
}

static void D3D12_SrvDescriptorFree(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle)
{
	(void)info;
	(void)cpu_handle;
	(void)gpu_handle;
}
#endif

static void EvtHydraHookD3D12PrePresent(
	IDXGISwapChain* pSwapChain,
	UINT SyncInterval,
	UINT Flags,
	PHYDRAHOOK_EVT_PRE_EXTENSION Extension
)
{
	(void)SyncInterval;
	if (Flags & DXGI_PRESENT_TEST)
		return;

	OpenCVContext* pCtx = ContextFromExtension(Extension);
	if (!pCtx)
		return;
	OpenCVContext& ctx = *pCtx;
	auto& d = ctx.d3d12;

	RenderGate gate(ctx);
	if (!gate.allow || d.resizeInProgress)
		return d.draws.Record(OverlayDrawResult::Inactive);

	DXGI_SWAP_CHAIN_DESC sd{};
	if (FAILED(pSwapChain->GetDesc(&sd)) || (d.window && d.window != sd.OutputWindow))
		return;
	ComPtr<IDXGISwapChain3> chain;
	if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&chain))))
		return;
	ComPtr<ID3D12CommandQueue> currentQueue;
	currentQueue.Attach(HydraHookEngineGetVerifiedD3D12CommandQueue(pSwapChain));
	if (!currentQueue)
		return d.draws.Record(OverlayDrawResult::QueueUnavailable);

	if (d.resizeDeferred || d.rebuildAfterResize || (d.chain && d.chain != pSwapChain))
	{
		if (!D3D12_WaitForGpu(ctx, 0) || !D3D12_CloseReadback(ctx, 0))
			return;
		if (d.rebuildAfterResize || d.chain != pSwapChain)
		{
			if (d.imguiInitialized && !Capture_DrainWindowHook(ctx))
				return;
			D3D12_CleanupInitResources(ctx);
		}
		d.resizeDeferred = false;
	}
	if (d.initialized && currentQueue.Get() != d.pCommandQueue)
		return d.draws.Record(OverlayDrawResult::QueueUnavailable);

	if (!d.initialized)
	{
		HydraHookEngineLogInfo("HydraHook-OpenCV: Grabbing D3D12 device and command queue from swapchain");

		if (FAILED(D3D12_DEVICE_FROM_SWAPCHAIN(pSwapChain, &d.pDevice)))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't get D3D12 device from swapchain");
			return;
		}

		currentQueue.CopyTo(&d.pCommandQueue);

		if (FAILED(d.pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&d.pCommandAllocator))))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't create D3D12 command allocator");
			D3D12_CleanupInitResources(ctx);
			return;
		}

		if (!D3D12_CreateCommandList(d))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't create D3D12 command list");
			D3D12_CleanupInitResources(ctx);
			return;
		}

		if (FAILED(d.pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.pFence))))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't create D3D12 fence");
			D3D12_CleanupInitResources(ctx);
			return;
		}

		d.hFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		if (!d.hFenceEvent)
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't create fence event");
			D3D12_CleanupInitResources(ctx);
			return;
		}

		D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
		rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvDesc.NumDescriptors = 1;
		rtvDesc.NodeMask = 1;
		if (FAILED(d.pDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&d.pRtvDescHeap))))
		{
			D3D12_CleanupInitResources(ctx);
			return;
		}
		d.renderTarget = d.pRtvDescHeap->GetCPUDescriptorHandleForHeapStart();

#ifdef _WIN64
		D3D12_DESCRIPTOR_HEAP_DESC srvDesc = {};
		srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		srvDesc.NumDescriptors = D3D12_SRV_HEAP_SIZE;
		srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(d.pDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&d.pSrvDescHeap))))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: Couldn't create D3D12 SRV descriptor heap");
			D3D12_CleanupInitResources(ctx);
			return;
		}
		d.srvDescriptorIncrement = d.pDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
#endif

		HydraHookEngineLogInfo("HydraHook-OpenCV: D3D12 initialized");
		d.chain = pSwapChain;
		d.window = sd.OutputWindow;
		d.initialized = true;
	}

	ComPtr<ID3D12Resource> backBuffer;
	if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer))))
		return;
	const auto sourceDesc = backBuffer->GetDesc();
	{
		auto& pending = ctx.pending;
		std::unique_lock lock(pending.mutex, std::try_to_lock);
		if (lock.owns_lock() && !pending.readbackFailed)
		{
			if (pending.readback)
			{
				const HRESULT hr = HydraHookD3D12ReadbackTrySubmit(pending.readback, backBuffer.Get(), currentQueue.Get());
				if (FAILED(hr))
				{
					pending.readbackFailed = true;
					HydraHookEngineLogError("HydraHook-OpenCV: D3D12 capture submission failed (0x%08X)",
						static_cast<unsigned>(hr));
				}
			}
			else if (!pending.readbackRequest)
			{
				pending.sourceDesc = sourceDesc;
				pending.readbackRequest = currentQueue;
				pending.cv.notify_one();
			}
		}
	}

#ifdef _WIN64
	if (!d.imguiInitialized)
	{
		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGui::StyleColorsDark();
		ImGui_ImplWin32_Init(sd.OutputWindow);

		ImGui_ImplDX12_InitInfo initInfo = {};
		initInfo.Device = d.pDevice;
		initInfo.CommandQueue = d.pCommandQueue;
		initInfo.NumFramesInFlight = 2;
		initInfo.RTVFormat = sd.BufferDesc.Format;
		initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
		initInfo.UserData = &ctx;
		initInfo.SrvDescriptorHeap = d.pSrvDescHeap;
		initInfo.SrvDescriptorAllocFn = D3D12_SrvDescriptorAlloc;
		initInfo.SrvDescriptorFreeFn = D3D12_SrvDescriptorFree;

		if (!ImGui_ImplDX12_Init(&initInfo))
		{
			HydraHookEngineLogError("HydraHook-OpenCV: ImGui_ImplDX12_Init failed");
			return;
		}
		d.imguiInitialized = true;
		HydraHookEngineLogInfo("HydraHook-OpenCV: ImGui D3D12 initialized");
	}
	Capture_TryHookWindow(ctx, sd.OutputWindow);
#endif

	if (FAILED(d.pDevice->GetDeviceRemovedReason()))
		return d.draws.Record(OverlayDrawResult::GraphicsError);
	if (!D3D12_WaitForGpu(ctx, 0))
		return d.draws.Record(d.fenceSignalFailed ? OverlayDrawResult::SignalFailed : OverlayDrawResult::GpuBusy);
	if (!d.pCommandList && !D3D12_CreateCommandList(d))
		return;
	if (FAILED(d.pCommandAllocator->Reset()) || FAILED(d.pCommandList->Reset(d.pCommandAllocator, nullptr)))
		return;

	d.pDevice->CreateRenderTargetView(backBuffer.Get(), nullptr, d.renderTarget);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {backBuffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
	d.pCommandList->ResourceBarrier(1, &barrier);
	d.pCommandList->OMSetRenderTargets(1, &d.renderTarget, FALSE, nullptr);

	bool showOverlay = ctx.showOverlay;
	Overlay_ToggleState(ctx.overlayToggle, VK_F12, showOverlay);
	ctx.showOverlay = showOverlay;

	if (ctx.showOverlay)
	{
#ifdef _WIN64
		d.pCommandList->SetDescriptorHeaps(1, &d.pSrvDescHeap);
		ImGui_ImplDX12_NewFrame();
		ImGui_ImplWin32_NewFrame();
		ImGui::NewFrame();

		PerceptionResults res;
		Capture_GetResults(ctx, res);
		Overlay_Render(static_cast<float>(sourceDesc.Width), static_cast<float>(sourceDesc.Height), res);
		Overlay_DrawDebugHUD(res);

		ImGui::Render();
		ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), d.pCommandList);
#endif
	}

	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	d.pCommandList->ResourceBarrier(1, &barrier);
	if (FAILED(d.pCommandList->Close()))
	{
		// A failed Close permanently invalidates this list. No work used it.
		d.pCommandList->Release();
		d.pCommandList = nullptr;
		return;
	}

	auto& pending = ctx.pending;
	std::unique_lock lock(pending.mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return d.draws.Record(OverlayDrawResult::WorkerBusy);
	pending.overlaySource = std::move(backBuffer);
	pending.overlayFence = d.pFence;
	pending.overlayFenceValue = d.fenceLastSignaledValue + 1;
	ID3D12CommandList* lists[]{d.pCommandList};
	d.pCommandQueue->ExecuteCommandLists(1, lists);
	const bool signaled = D3D12_SignalOverlay(d);
	pending.cv.notify_one();
	d.draws.Record(signaled ? OverlayDrawResult::Submitted : OverlayDrawResult::SignalFailed);
}

static void EvtHydraHookD3D12PreResizeBuffers(
	IDXGISwapChain* pSwapChain,
	UINT BufferCount,
	UINT Width,
	UINT Height,
	DXGI_FORMAT NewFormat,
	UINT SwapChainFlags,
	PHYDRAHOOK_EVT_PRE_EXTENSION Extension
)
{
	(void)BufferCount;
	(void)Width;
	(void)Height;
	(void)NewFormat;
	(void)SwapChainFlags;

	OpenCVContext* pCtx = ContextFromExtension(Extension);
	if (!pCtx)
		return;
	OpenCVContext& ctx = *pCtx;

	RenderGate gate(ctx);
	if (!gate.allow || ctx.d3d12.chain != pSwapChain)
		return;

	// Give a CPU poll a short chance to release the session lock. GPU work
	// still uses a zero-timeout check and can defer the host resize.
	if (!D3D12_WaitForGpu(ctx, 0) || !D3D12_CloseReadback(ctx, 0, std::chrono::milliseconds(5)))
	{
		ctx.d3d12.resizeDeferred = true;
		HydraHookEngineDeferD3D12Resize(Extension);
		HydraHookEngineLogError("HydraHook-OpenCV: deferred resize while GPU work drains");
		return;
	}
	ctx.d3d12.resizeDeferred = false;
	ctx.d3d12.resizeInProgress = true;
	ctx.d3d12.rebuildAfterResize = true;
}

static void EvtHydraHookD3D12PostResizeBuffers(
	IDXGISwapChain* pSwapChain,
	UINT BufferCount,
	UINT Width,
	UINT Height,
	DXGI_FORMAT NewFormat,
	UINT SwapChainFlags,
	PHYDRAHOOK_EVT_POST_EXTENSION Extension
)
{
	(void)BufferCount;
	(void)Width;
	(void)Height;
	(void)NewFormat;
	(void)SwapChainFlags;

	OpenCVContext* pCtx = ContextFromExtension(Extension);
	if (!pCtx)
		return;
	OpenCVContext& ctx = *pCtx;
	auto& d = ctx.d3d12;

	RenderGate gate(ctx);
	if (gate.allow && d.chain == pSwapChain)
		d.resizeInProgress = false;
}

#pragma endregion
