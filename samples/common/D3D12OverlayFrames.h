#pragma once

#include "OverlayDrawStats.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <chrono>
#include <thread>
#include <utility>

namespace hydrahook::samples
{
	// All methods are serialized by the rendering host. The slot index advances
	// once per ImGui draw so its upload buffers follow the same in-flight limit.
	class D3D12OverlayFrames
	{
	public:
		static constexpr UINT Count = 4;

		bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue)
		{
			device_ = device;
			queue_ = queue;
			D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, Count,
				D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
			if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&targets_))) ||
				FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
				return false;
			auto target = targets_->GetCPUDescriptorHandleForHeapStart();
			for (auto& slot : slots_)
			{
				if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
					!CreateList(slot))
					return false;
				slot.target = target;
				target.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
			}
			return true;
		}

		OverlayDrawResult Begin(ID3D12Resource* buffer, ID3D12GraphicsCommandList*& list,
			D3D12_CPU_DESCRIPTOR_HANDLE& target)
		{
			const auto completed = fence_->GetCompletedValue();
			if (completed == UINT64_MAX || FAILED(device_->GetDeviceRemovedReason()))
				return OverlayDrawResult::GraphicsError;
			if (pendingSignal_ && !Signal())
				return OverlayDrawResult::SignalFailed;

			auto& slot = slots_[next_];
			if (completed < slot.submitted)
				return OverlayDrawResult::GpuBusy;
			slot.source.Reset();
			if ((!slot.list && !CreateList(slot)) || FAILED(slot.allocator->Reset()) ||
				FAILED(slot.list->Reset(slot.allocator.Get(), nullptr)))
				return OverlayDrawResult::GraphicsError;

			device_->CreateRenderTargetView(buffer, nullptr, slot.target);
			target = slot.target;
			list = slot.list.Get();
			return OverlayDrawResult::Submitted;
		}

		OverlayDrawResult Submit(ID3D12Resource* buffer)
		{
			auto& slot = slots_[next_];
			next_ = (next_ + 1) % Count;
			if (FAILED(slot.list->Close()))
			{
				slot.list.Reset();
				return OverlayDrawResult::GraphicsError;
			}
			slot.source = buffer;
			slot.submitted = ++submitted_;
			ID3D12CommandList* lists[]{slot.list.Get()};
			queue_->ExecuteCommandLists(1, lists);
			return Signal() ? OverlayDrawResult::Submitted : OverlayDrawResult::SignalFailed;
		}

		bool RetireCompleted()
		{
			if (!fence_)
				return true;
			const auto completed = fence_->GetCompletedValue();
			for (auto& slot : slots_)
				if (completed >= slot.submitted)
					slot.source.Reset();
			return completed >= submitted_;
		}

		bool Wait(std::chrono::milliseconds timeout)
		{
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			do
			{
				if (RetireCompleted())
					return true;
				if (pendingSignal_ && !Signal())
					return RetireCompleted();
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			} while (true);
		}

	private:
		struct Slot
		{
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
			Microsoft::WRL::ComPtr<ID3D12Resource> source;
			D3D12_CPU_DESCRIPTOR_HANDLE target{};
			UINT64 submitted = 0;
		};

		bool CreateList(Slot& slot)
		{
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
			if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
				nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close()))
				return false;
			slot.list = std::move(list);
			return true;
		}

		bool Signal()
		{
			pendingSignal_ = FAILED(queue_->Signal(fence_.Get(), submitted_));
			return !pendingSignal_;
		}

		Microsoft::WRL::ComPtr<ID3D12Device> device_;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
		Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> targets_;
		std::array<Slot, Count> slots_;
		UINT next_ = 0;
		UINT64 submitted_ = 0;
		bool pendingSignal_ = false;
	};
}
