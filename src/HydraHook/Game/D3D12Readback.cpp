#include "HydraHook/Engine/HydraHookD3D12Readback.h"

#ifndef HYDRAHOOK_NO_D3D12

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace
{
	constexpr UINT64 RemovedFence = UINT64_MAX;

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
}

struct _HYDRAHOOK_D3D12_READBACK
{
	struct Slot
	{
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		ComPtr<ID3D12Resource> readback;
		ComPtr<ID3D12Resource> source;
		UINT64 fenceValue = 0;
		std::uint64_t id = 0;
		LONGLONG timestampQpc = 0;
	};

	ComPtr<IDXGISwapChain3> swapChain;
	ComPtr<ID3D12Device> device;
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<IUnknown> queueIdentity;
	ComPtr<ID3D12Fence> fence;
	std::array<Slot, 3> slots;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT64 readbackBytes = 0;
	UINT rowBytes = 0;
	UINT64 lastFence = 0;
	HRESULT submissionError = S_OK;
	UINT64 nextFrameId = 1;
	std::mutex mutex;
};

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackCreate(IDXGISwapChain3* SwapChain,
    ID3D12CommandQueue* Queue, PHYDRAHOOK_D3D12_READBACK* Readback)
{
	if (!Readback)
		return E_POINTER;
	*Readback = nullptr;
	if (!SwapChain || !Queue || Queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
		return E_INVALIDARG;

	std::unique_ptr<_HYDRAHOOK_D3D12_READBACK> state(new (std::nothrow) _HYDRAHOOK_D3D12_READBACK);
	if (!state)
		return E_OUTOFMEMORY;
	state->swapChain = SwapChain;
	state->queue = Queue;
	HRESULT hr = state->queue.As(&state->queueIdentity);
	if (FAILED(hr))
		return hr;
	hr = SwapChain->GetDevice(IID_PPV_ARGS(&state->device));
	if (FAILED(hr))
		return hr;

	ComPtr<ID3D12Device> queueDevice;
	hr = Queue->GetDevice(IID_PPV_ARGS(&queueDevice));
	if (FAILED(hr))
		return hr;
	ComPtr<IUnknown> queueDeviceIdentity;
	ComPtr<IUnknown> swapChainDeviceIdentity;
	hr = queueDevice.As(&queueDeviceIdentity);
	if (FAILED(hr))
		return hr;
	hr = state->device.As(&swapChainDeviceIdentity);
	if (FAILED(hr))
		return hr;
	if (queueDeviceIdentity.Get() != swapChainDeviceIdentity.Get())
		return E_INVALIDARG;
	if (state->device->GetNodeCount() != 1)
		return DXGI_ERROR_UNSUPPORTED;

	ComPtr<ID3D12Resource> backBuffer;
	hr = SwapChain->GetBuffer(SwapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer));
	if (FAILED(hr))
		return hr;
	const auto desc = backBuffer->GetDesc();
	const auto pixelSize = PixelSize(desc.Format);
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
		desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || pixelSize == 0)
		return DXGI_ERROR_UNSUPPORTED;

	UINT rows = 0;
	UINT64 rowBytes = 0;
	state->device->GetCopyableFootprints(
		&desc, 0, 1, 0, &state->footprint, &rows, &rowBytes, &state->readbackBytes);
	if (rows != desc.Height || rowBytes != desc.Width * pixelSize || rowBytes > (std::numeric_limits<UINT>::max)() ||
		state->readbackBytes > (std::numeric_limits<std::size_t>::max)())
		return E_INVALIDARG;
	state->rowBytes = static_cast<UINT>(rowBytes);

	hr = state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence));
	if (FAILED(hr))
		return hr;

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
	*Readback = state.release();
	return S_OK;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackDestroy(PHYDRAHOOK_D3D12_READBACK* Readback, DWORD TimeoutMs)
{
	if (!Readback)
		return E_POINTER;
	if (!*Readback)
		return S_OK;

	auto& state = **Readback;
	if (FAILED(state.submissionError) && SUCCEEDED(state.device->GetDeviceRemovedReason()))
	{
		// A successful signal on this queue covers the copy whose original signal failed.
		const HRESULT hr = state.queue->Signal(state.fence.Get(), state.lastFence);
		if (FAILED(hr) && SUCCEEDED(state.device->GetDeviceRemovedReason()))
			return hr;
		if (SUCCEEDED(hr))
			state.submissionError = S_OK;
	}

	const auto started = Clock::now();
	while (state.fence->GetCompletedValue() < state.lastFence)
	{
		if (FAILED(state.device->GetDeviceRemovedReason()))
			break;
		if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started) >= std::chrono::milliseconds(TimeoutMs))
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	delete *Readback;
	*Readback = nullptr;
	return S_OK;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTrySubmit(PHYDRAHOOK_D3D12_READBACK Readback,
    ID3D12CommandQueue* CurrentQueue)
{
	if (!Readback || !CurrentQueue)
		return E_INVALIDARG;

	auto& state = *Readback;
	if (CurrentQueue != state.queue.Get())
	{
		ComPtr<IUnknown> identity;
		if (FAILED(CurrentQueue->QueryInterface(IID_PPV_ARGS(&identity))) ||
			identity.Get() != state.queueIdentity.Get())
			return S_FALSE;
	}
	const std::unique_lock lock(state.mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return S_FALSE;
	if (state.fence->GetCompletedValue() == RemovedFence || FAILED(state.device->GetDeviceRemovedReason()))
		return DXGI_ERROR_DEVICE_REMOVED;
	if (FAILED(state.submissionError))
		return state.submissionError;

	const auto slot = std::ranges::find_if(state.slots, [](const auto& entry) { return entry.fenceValue == 0; });
	if (slot == state.slots.end())
		return S_FALSE;

	ComPtr<ID3D12Resource> backBuffer;
	HRESULT hr = state.swapChain->GetBuffer(state.swapChain->GetCurrentBackBufferIndex(),
		IID_PPV_ARGS(&backBuffer));
	if (FAILED(hr))
		return hr;
	const auto desc = backBuffer->GetDesc();
	const auto& footprint = state.footprint.Footprint;
	if (desc.Width != footprint.Width || desc.Height != footprint.Height || desc.Format != footprint.Format)
		return DXGI_ERROR_INVALID_CALL;

	hr = slot->allocator->Reset();
	if (FAILED(hr))
		return hr;
	hr = slot->list->Reset(slot->allocator.Get(), nullptr);
	if (FAILED(hr))
		return hr;

	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {backBuffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
	slot->list->ResourceBarrier(1, &barrier);

	D3D12_TEXTURE_COPY_LOCATION source{};
	source.pResource = backBuffer.Get();
	source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION dest{};
	dest.pResource = slot->readback.Get();
	dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dest.PlacedFootprint = state.footprint;
	slot->list->CopyTextureRegion(&dest, 0, 0, 0, &source, nullptr);

	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	slot->list->ResourceBarrier(1, &barrier);
	hr = slot->list->Close();
	if (FAILED(hr))
		return hr;

	slot->source = std::move(backBuffer);
	slot->fenceValue = ++state.lastFence;
	slot->id = state.nextFrameId++;
	LARGE_INTEGER timestamp{};
	QueryPerformanceCounter(&timestamp);
	slot->timestampQpc = timestamp.QuadPart;
	ID3D12CommandList* lists[]{slot->list.Get()};
	state.queue->ExecuteCommandLists(1, lists);
	hr = state.queue->Signal(state.fence.Get(), slot->fenceValue);
	if (FAILED(hr))
		state.submissionError = hr;
	return hr;
}

HYDRAHOOK_API HRESULT HydraHookD3D12ReadbackTryReadLatest(PHYDRAHOOK_D3D12_READBACK Readback,
    HYDRAHOOK_D3D12_READBACK_FRAME* Frame)
{
	if (!Readback || !Frame || Frame->Pixels)
		return E_INVALIDARG;
	auto& state = *Readback;
	const std::unique_lock lock(state.mutex, std::try_to_lock);
	if (!lock.owns_lock())
		return S_FALSE;

	const auto completed = state.fence->GetCompletedValue();
	if (completed == RemovedFence || FAILED(state.device->GetDeviceRemovedReason()))
		return DXGI_ERROR_DEVICE_REMOVED;
	if (FAILED(state.submissionError))
		return state.submissionError;

	_HYDRAHOOK_D3D12_READBACK::Slot* newest = nullptr;
	for (auto& slot : state.slots)
	{
		if (slot.fenceValue != 0 && slot.fenceValue <= completed &&
			(!newest || slot.fenceValue > newest->fenceValue))
			newest = &slot;
	}
	if (!newest)
		return S_FALSE;

	const auto& footprint = state.footprint.Footprint;
	std::unique_ptr<BYTE[]> pixels(new (std::nothrow) BYTE[static_cast<SIZE_T>(state.rowBytes) * footprint.Height]);
	if (!pixels)
		return E_OUTOFMEMORY;
	const D3D12_RANGE readRange{static_cast<SIZE_T>(state.footprint.Offset), static_cast<SIZE_T>(state.readbackBytes)};
	void* mapped = nullptr;
	const HRESULT hr = newest->readback->Map(0, &readRange, &mapped);
	if (FAILED(hr))
		return hr;

	const auto* src = static_cast<const std::byte*>(mapped) + static_cast<std::size_t>(state.footprint.Offset);
	for (UINT row = 0; row < footprint.Height; ++row)
	{
		std::memcpy(pixels.get() + static_cast<SIZE_T>(row) * state.rowBytes,
			src + static_cast<std::size_t>(row) * footprint.RowPitch, state.rowBytes);
	}
	const D3D12_RANGE noWrites{};
	newest->readback->Unmap(0, &noWrites);

	for (auto& slot : state.slots)
	{
		if (slot.fenceValue != 0 && slot.fenceValue <= completed)
		{
			slot.source.Reset();
			slot.fenceValue = 0;
		}
	}
	*Frame = {footprint.Width, footprint.Height, state.rowBytes, footprint.Format,
		newest->id, newest->timestampQpc, pixels.release()};
	return S_OK;
}

HYDRAHOOK_API void HydraHookD3D12ReadbackReleaseFrame(HYDRAHOOK_D3D12_READBACK_FRAME* Frame)
{
	if (Frame)
	{
		delete[] Frame->Pixels;
		*Frame = {};
	}
}

#endif
