#pragma once

#include "OverlayDrawStats.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <utility>

namespace hydrahook::samples
{
	// All methods are serialized by the rendering host. The slot index advances
	// once per ImGui draw so its upload buffers follow the same in-flight limit.
	class D3D12OverlayFrames
	{
	public:
		static constexpr UINT Count = 4;

		D3D12OverlayFrames() = default;
		D3D12OverlayFrames(const D3D12OverlayFrames&) = delete;
		D3D12OverlayFrames& operator=(const D3D12OverlayFrames&) = delete;

		D3D12OverlayFrames(D3D12OverlayFrames&& other) noexcept
		{
			*this = std::move(other);
		}

		D3D12OverlayFrames& operator=(D3D12OverlayFrames&& other) noexcept
		{
			if (this == &other)
				return *this;
			CloseEvent();
			device_ = std::move(other.device_);
			queue_ = std::move(other.queue_);
			fence_ = std::move(other.fence_);
			targets_ = std::move(other.targets_);
			slots_ = std::move(other.slots_);
			next_ = other.next_;
			submitted_ = other.submitted_;
			pendingSignal_ = other.pendingSignal_;
			fenceEvent_ = other.fenceEvent_;
			other.fenceEvent_ = nullptr;
			other.next_ = 0;
			other.submitted_ = 0;
			other.pendingSignal_ = false;
			return *this;
		}

		~D3D12OverlayFrames()
		{
			CloseEvent();
		}

		bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue)
		{
			device_ = device;
			queue_ = queue;
			D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, Count,
				D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
			if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&targets_))) ||
				FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
				return false;
			fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!fenceEvent_)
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
			if (completed == UINT64_MAX)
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
			if (RetireCompleted())
				return true;
			if (pendingSignal_ && !Signal())
				return RetireCompleted();
			if (timeout.count() <= 0)
				return RetireCompleted();
			if (!fence_ || !fenceEvent_)
				return false;
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			for (;;)
			{
				if (FAILED(fence_->SetEventOnCompletion(submitted_, fenceEvent_)))
					return RetireCompleted();
				if (RetireCompleted())
					return true;
				const auto now = std::chrono::steady_clock::now();
				if (now >= deadline)
					return RetireCompleted();
				auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
				if (remainingMs <= 0)
					remainingMs = 1;
				const DWORD ms = remainingMs > MAXDWORD ? INFINITE : static_cast<DWORD>(remainingMs);
				WaitForSingleObject(fenceEvent_, ms);
				if (RetireCompleted())
					return true;
			}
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

		void CloseEvent()
		{
			if (fenceEvent_)
			{
				CloseHandle(fenceEvent_);
				fenceEvent_ = nullptr;
			}
		}

		Microsoft::WRL::ComPtr<ID3D12Device> device_;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
		Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> targets_;
		std::array<Slot, Count> slots_;
		UINT next_ = 0;
		UINT64 submitted_ = 0;
		bool pendingSignal_ = false;
		HANDLE fenceEvent_ = nullptr;
	};
}
