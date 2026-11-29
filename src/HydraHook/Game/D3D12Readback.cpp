#include "HydraHook/Engine/HydraHookD3D12Readback.h"

#ifndef HYDRAHOOK_NO_D3D12

#include "Game.h"
#include "Utils/SrwLock.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace
{
	constexpr UINT64 RemovedFence = UINT64_MAX;
	constexpr std::size_t kMaxPooledBuffers = 3;

	UINT PixelSize(DXGI_FORMAT format)
	{
		switch (format)
		{
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return 4;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			return 8;
		default:
			return 0;
		}
	}

	struct PooledBuffer
	{
		std::unique_ptr<BYTE[]> data;
		std::size_t capacity = 0;
	};

	SRWLOCK g_pixelPoolLock = SRWLOCK_INIT;
	std::array<PooledBuffer, kMaxPooledBuffers> g_pixelPool{};
	std::size_t g_pixelPoolSize = 0;
	std::atomic<int> g_activeSessions{0};

	BYTE* AcquirePixelBuffer(std::size_t bytes)
	{
		{
			SrwExclusiveLock lock(&g_pixelPoolLock);
			for (std::size_t i = 0; i < g_pixelPoolSize; ++i)
			{
				if (g_pixelPool[i].capacity >= bytes)
				{
					BYTE* pixels = g_pixelPool[i].data.release();
					g_pixelPool[i] = std::move(g_pixelPool[g_pixelPoolSize - 1]);
					g_pixelPool[g_pixelPoolSize - 1] = {};
					--g_pixelPoolSize;
					return pixels;
				}
			}
		}
		return new (std::nothrow) BYTE[bytes];
	}

	void ReleasePixelBuffer(const BYTE* pixels, std::size_t capacity)
	{
		auto* mutablePixels = const_cast<BYTE*>(pixels);
		if (!mutablePixels)
			return;
		if (g_activeSessions.load(std::memory_order_relaxed) <= 0)
		{
			delete[] mutablePixels;
			return;
		}

		SrwExclusiveLock lock(&g_pixelPoolLock);
		if (g_activeSessions.load(std::memory_order_relaxed) <= 0 || g_pixelPoolSize >= kMaxPooledBuffers)
		{
			lock.unlock();
			delete[] mutablePixels;
			return;
		}
		g_pixelPool[g_pixelPoolSize++] = {std::unique_ptr<BYTE[]>(mutablePixels), capacity};
	}

	void ClearPixelPoolIfIdle()
	{
		SrwExclusiveLock lock(&g_pixelPoolLock);
		if (g_activeSessions.load(std::memory_order_relaxed) == 0)
		{
			g_pixelPool = {};
			g_pixelPoolSize = 0;
		}
	}
}

struct _HYDRAHOOK_D3D12_READBACK
{
	enum class SlotState
	{
		Free,
		InFlight,
		Reading
	};

	struct Slot
	{
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		ComPtr<ID3D12Resource> readback;
		ComPtr<ID3D12Resource> source;
		UINT64 fenceValue = 0;
		std::uint64_t id = 0;
		LONGLONG timestampQpc = 0;
		SlotState state = SlotState::Free;
	};

	ComPtr<ID3D12Device> device;
	ComPtr<IUnknown> deviceIdentity;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<IUnknown> queueIdentity;
	ComPtr<ID3D12Fence> fence;
	HANDLE fenceEvent = nullptr;
	std::array<Slot, 3> slots;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	D3D12_BOX region{};
	UINT64 sourceWidth = 0;
	UINT sourceHeight = 0;
	UINT64 readbackBytes = 0;
	UINT rowBytes = 0;
	UINT64 lastFence = 0;
	HRESULT submissionError = S_OK;
	UINT64 nextFrameId = 1;
	std::mutex mutex;
	std::atomic<int> readers{0};

	~_HYDRAHOOK_D3D12_READBACK()
	{
		if (fenceEvent)
			CloseHandle(fenceEvent);
	}
};

static HRESULT CreateReadback(ID3D12CommandQueue* Queue, const D3D12_RESOURCE_DESC* SourceDesc,
	const RECT* SourceRect, PHYDRAHOOK_D3D12_READBACK* Readback)
{
	if (!Readback)
		return E_POINTER;
	*Readback = nullptr;
	if (!SourceDesc || !Queue || Queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return E_INVALIDARG;

	const auto& desc = *SourceDesc;
	const auto pixelSize = PixelSize(desc.Format);
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
		desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || pixelSize == 0)
		return DXGI_ERROR_UNSUPPORTED;
	if (desc.Width == 0 || desc.Width > (std::numeric_limits<UINT>::max)() || desc.Height == 0)
		return E_INVALIDARG;

	D3D12_BOX region{0, 0, 0, static_cast<UINT>(desc.Width), desc.Height, 1};
	if (SourceRect)
	{
		const auto& rect = *SourceRect;
		if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top ||
			static_cast<UINT64>(rect.right) > desc.Width || static_cast<UINT>(rect.bottom) > desc.Height)
			return E_INVALIDARG;
		region = {static_cast<UINT>(rect.left), static_cast<UINT>(rect.top), 0,
			static_cast<UINT>(rect.right), static_cast<UINT>(rect.bottom), 1};
	}
	auto copyDesc = desc;
	copyDesc.Width = region.right - region.left;
	copyDesc.Height = region.bottom - region.top;

	std::unique_ptr<_HYDRAHOOK_D3D12_READBACK> state(new (std::nothrow) _HYDRAHOOK_D3D12_READBACK);
	if (!state)
		return E_OUTOFMEMORY;
	state->queue = Queue;
	HRESULT hr = state->queue.As(&state->queueIdentity);
	if (FAILED(hr))
		return hr;
	hr = Queue->GetDevice(IID_PPV_ARGS(&state->device));
	if (FAILED(hr))
		return hr;
	hr = state->device.As(&state->deviceIdentity);
	if (FAILED(hr))
		return hr;
	if (state->device->GetNodeCount() != 1)
		return DXGI_ERROR_UNSUPPORTED;

	state->region = region;
	state->sourceWidth = desc.Width;
	state->sourceHeight = desc.Height;
	UINT rows = 0;
	UINT64 rowBytes = 0;
	state->device->GetCopyableFootprints(
		&copyDesc, 0, 1, 0, &state->footprint, &rows, &rowBytes, &state->readbackBytes);
	if (rows != copyDesc.Height || rowBytes != copyDesc.Width * pixelSize || rowBytes > (std::numeric_limits<UINT>::max)() ||
		state->readbackBytes > (std::numeric_limits<std::size_t>::max)())
		return E_INVALIDARG;
	state->rowBytes = static_cast<UINT>(rowBytes);

	hr = state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence));
	if (FAILED(hr))
		return hr;
	state->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!state->fenceEvent)
		return HRESULT_FROM_WIN32(GetLastError());

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC buffer{};
	buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer.Width = state->readbackBytes;
	buffer.Height = 1;
	buffer.DepthOrArraySize = 1;
	buffer.MipLevels = 1;
	buffer.SampleDesc.Count = 1;
	buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	for (auto& slot : state->slots)
	{
		hr = state->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
		if (FAILED(hr))
			return hr;
		hr = state->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list));
		if (FAILED(hr))
			return hr;
		hr = slot.list->Close();
		if (FAILED(hr))
			return hr;
		hr = state->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback));
		if (FAILED(hr))
			return hr;
	}
	g_activeSessions.fetch_add(1, std::memory_order_relaxed);
	*Readback = state.release();
	return S_OK;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackCreate(ID3D12CommandQueue* Queue,
	const D3D12_RESOURCE_DESC* SourceDesc, PHYDRAHOOK_D3D12_READBACK* Readback)
{
	return CreateReadback(Queue, SourceDesc, nullptr, Readback);
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackCreateRegion(ID3D12CommandQueue* Queue,
	const D3D12_RESOURCE_DESC* SourceDesc, const RECT* SourceRect, PHYDRAHOOK_D3D12_READBACK* Readback)
{
	if (!Readback)
		return E_POINTER;
	if (!SourceRect)
	{
		*Readback = nullptr;
		return E_INVALIDARG;
	}
	return CreateReadback(Queue, SourceDesc, SourceRect, Readback);
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackDestroy(PHYDRAHOOK_D3D12_READBACK* Readback, DWORD TimeoutMs)
{
	if (!Readback)
		return E_POINTER;
	if (!*Readback)
		return S_OK;

	auto& state = **Readback;
	if (FAILED(state.submissionError) && state.fence->GetCompletedValue() != RemovedFence)
	{
		// A successful signal on this queue covers the copy whose original signal failed.
		const HRESULT hr = state.queue->Signal(state.fence.Get(), state.lastFence);
		if (FAILED(hr) && state.fence->GetCompletedValue() != RemovedFence)
			return hr;
		if (SUCCEEDED(hr))
			state.submissionError = S_OK;
	}

	const auto started = Clock::now();
	if (state.fence->GetCompletedValue() < state.lastFence)
	{
		if (TimeoutMs == 0)
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		if (state.fenceEvent)
		{
			const HRESULT waitHr = state.fence->SetEventOnCompletion(state.lastFence, state.fenceEvent);
			if (FAILED(waitHr))
				return waitHr;
			while (state.fence->GetCompletedValue() < state.lastFence)
			{
				if (state.fence->GetCompletedValue() == RemovedFence)
					break;
				const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
					Clock::now() - started);
				const auto limit = std::chrono::milliseconds(TimeoutMs);
				if (elapsed >= limit)
					return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
				const DWORD remaining = static_cast<DWORD>((limit - elapsed).count());
				WaitForSingleObject(state.fenceEvent, remaining);
			}
		}
		else
		{
			while (state.fence->GetCompletedValue() < state.lastFence)
			{
				if (state.fence->GetCompletedValue() == RemovedFence)
					break;
				if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started)
					>= std::chrono::milliseconds(TimeoutMs))
					return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
				SwitchToThread();
			}
		}
	}

	while (state.readers.load(std::memory_order_acquire) > 0)
	{
		if (TimeoutMs == 0)
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started)
			>= std::chrono::milliseconds(TimeoutMs))
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		SwitchToThread();
	}

	delete *Readback;
	*Readback = nullptr;
	if (g_activeSessions.fetch_sub(1, std::memory_order_acq_rel) == 1)
		ClearPixelPoolIfIdle();
	return S_OK;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTrySubmit(PHYDRAHOOK_D3D12_READBACK Readback,
    ID3D12Resource* Source, ID3D12CommandQueue* CurrentQueue)
{
	if (!Readback || !Source || !CurrentQueue)
		return E_INVALIDARG;

	auto& state = *Readback;
	if (CurrentQueue != state.queue.Get())
	{
		ComPtr<IUnknown> identity;
		if (FAILED(CurrentQueue->QueryInterface(IID_PPV_ARGS(&identity))) ||
			identity.Get() != state.queueIdentity.Get())
			return S_FALSE;
	}
	std::unique_lock lock(state.mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return S_FALSE;
	const auto completed = state.fence->GetCompletedValue();
	if (completed == RemovedFence)
	{
		(void)state.device->GetDeviceRemovedReason();
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	if (FAILED(state.submissionError))
		return state.submissionError;

	ComPtr<ID3D12Resource> retired[3];
	std::size_t retiredCount = 0;
	_HYDRAHOOK_D3D12_READBACK::Slot* newestCompleted = nullptr;
	for (auto& slot : state.slots)
	{
		if (slot.state != _HYDRAHOOK_D3D12_READBACK::SlotState::InFlight || slot.fenceValue == 0
			|| slot.fenceValue > completed)
			continue;
		retired[retiredCount++] = std::move(slot.source);
		if (!newestCompleted || slot.fenceValue > newestCompleted->fenceValue)
		{
			if (newestCompleted)
			{
				newestCompleted->fenceValue = 0;
				newestCompleted->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
			}
			newestCompleted = &slot;
		}
		else
		{
			slot.fenceValue = 0;
			slot.state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
		}
	}

	const auto slot = std::ranges::find_if(state.slots, [](const auto& entry)
	{
		return entry.state == _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
	});
	if (slot == state.slots.end())
	{
		lock.unlock();
		return S_FALSE;
	}

	const auto desc = Source->GetDesc();
	const auto& footprint = state.footprint.Footprint;
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
		desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.Width != state.sourceWidth ||
		desc.Height != state.sourceHeight || desc.Format != footprint.Format)
	{
		lock.unlock();
		return DXGI_ERROR_INVALID_CALL;
	}

	ComPtr<IUnknown> sourceDevice;
	HRESULT hr = Source->GetDevice(IID_PPV_ARGS(&sourceDevice));
	if (FAILED(hr))
	{
		lock.unlock();
		return hr;
	}
	if (sourceDevice.Get() != state.deviceIdentity.Get())
	{
		lock.unlock();
		return E_INVALIDARG;
	}

	hr = slot->allocator->Reset();
	if (FAILED(hr))
	{
		lock.unlock();
		return hr;
	}
	hr = slot->list->Reset(slot->allocator.Get(), nullptr);
	if (FAILED(hr))
	{
		lock.unlock();
		return hr;
	}

	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {Source, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
	slot->list->ResourceBarrier(1, &barrier);

	D3D12_TEXTURE_COPY_LOCATION source{};
	source.pResource = Source;
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION dest{};
	dest.pResource = slot->readback.Get();
	dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dest.PlacedFootprint = state.footprint;
	const bool fullFrame = state.region.left == 0 && state.region.top == 0 &&
		state.region.right == state.sourceWidth && state.region.bottom == state.sourceHeight;
	slot->list->CopyTextureRegion(&dest, 0, 0, 0, &source, fullFrame ? nullptr : &state.region);

	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	slot->list->ResourceBarrier(1, &barrier);
	hr = slot->list->Close();
	if (FAILED(hr))
	{
		lock.unlock();
		return hr;
	}

	slot->source = Source;
	slot->fenceValue = ++state.lastFence;
	slot->id = state.nextFrameId++;
	slot->state = _HYDRAHOOK_D3D12_READBACK::SlotState::InFlight;
	LARGE_INTEGER timestamp{};
	QueryPerformanceCounter(&timestamp);
	slot->timestampQpc = timestamp.QuadPart;
	ID3D12CommandList* lists[]{slot->list.Get()};
	{
		ScopedSuppressD3D12QueueCapture suppress;
		state.queue->ExecuteCommandLists(1, lists);
	}
	hr = state.queue->Signal(state.fence.Get(), slot->fenceValue);
	if (FAILED(hr))
		state.submissionError = hr;

	lock.unlock();
	for (std::size_t i = 0; i < retiredCount; ++i)
		retired[i].Reset();
	return hr;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTryReadLatest(PHYDRAHOOK_D3D12_READBACK Readback,
    HYDRAHOOK_D3D12_READBACK_FRAME* Frame)
{
	if (!Readback || !Frame || Frame->Pixels)
		return E_INVALIDARG;
	auto& state = *Readback;
	std::unique_lock lock(state.mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return S_FALSE;

	const auto completed = state.fence->GetCompletedValue();
	if (completed == RemovedFence)
	{
		(void)state.device->GetDeviceRemovedReason();
		return DXGI_ERROR_DEVICE_REMOVED;
	}
	if (FAILED(state.submissionError))
		return state.submissionError;

	_HYDRAHOOK_D3D12_READBACK::Slot* newest = nullptr;
	ComPtr<ID3D12Resource> retired[3];
	std::size_t retiredCount = 0;
	for (auto& slot : state.slots)
	{
		if (slot.state != _HYDRAHOOK_D3D12_READBACK::SlotState::InFlight || slot.fenceValue == 0
			|| slot.fenceValue > completed)
			continue;
		if (!newest || slot.fenceValue > newest->fenceValue)
		{
			if (newest)
			{
				retired[retiredCount++] = std::move(newest->source);
				newest->fenceValue = 0;
				newest->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
			}
			newest = &slot;
		}
		else
		{
			retired[retiredCount++] = std::move(slot.source);
			slot.fenceValue = 0;
			slot.state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
		}
	}
	if (!newest)
		return S_FALSE;

	newest->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Reading;
	state.readers.fetch_add(1, std::memory_order_acq_rel);
	retired[retiredCount++] = std::move(newest->source);
	lock.unlock();

	const auto& footprint = state.footprint.Footprint;
	const std::size_t bytes = static_cast<std::size_t>(state.rowBytes) * footprint.Height;
	BYTE* pixels = AcquirePixelBuffer(bytes);
	if (!pixels)
	{
		{
			std::lock_guard relock(state.mutex);
			newest->fenceValue = 0;
			newest->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
		}
		state.readers.fetch_sub(1, std::memory_order_release);
		return E_OUTOFMEMORY;
	}

	const D3D12_RANGE readRange{static_cast<SIZE_T>(state.footprint.Offset), static_cast<SIZE_T>(state.readbackBytes)};
	void* mapped = nullptr;
	const HRESULT hr = newest->readback->Map(0, &readRange, &mapped);
	if (FAILED(hr))
	{
		ReleasePixelBuffer(pixels, bytes);
		{
			std::lock_guard relock(state.mutex);
			newest->fenceValue = 0;
			newest->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
		}
		state.readers.fetch_sub(1, std::memory_order_release);
		return hr;
	}

	const auto* src = static_cast<const std::byte*>(mapped) + static_cast<std::size_t>(state.footprint.Offset);
	for (UINT row = 0; row < footprint.Height; ++row)
	{
		std::memcpy(pixels + static_cast<SIZE_T>(row) * state.rowBytes,
			src + static_cast<std::size_t>(row) * footprint.RowPitch, state.rowBytes);
	}
	const D3D12_RANGE noWrites{};
	newest->readback->Unmap(0, &noWrites);

	const auto id = newest->id;
	const auto timestampQpc = newest->timestampQpc;
	{
		std::lock_guard relock(state.mutex);
		newest->fenceValue = 0;
		newest->state = _HYDRAHOOK_D3D12_READBACK::SlotState::Free;
	}
	state.readers.fetch_sub(1, std::memory_order_release);

	*Frame = {footprint.Width, footprint.Height, state.rowBytes, footprint.Format,
		id, timestampQpc, pixels};
	return S_OK;
}

HYDRAHOOK_API void HydraHookD3D12ReadbackReleaseFrame(HYDRAHOOK_D3D12_READBACK_FRAME* Frame)
{
	if (!Frame)
		return;
	if (Frame->Pixels)
	{
		const std::size_t bytes = static_cast<std::size_t>(Frame->RowPitch) * Frame->Height;
		ReleasePixelBuffer(Frame->Pixels, bytes);
	}
	*Frame = {};
}

#endif
