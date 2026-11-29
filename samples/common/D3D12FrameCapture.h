#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace hydrahook::samples
{
	enum class CaptureMode
	{
		Disabled,
		OnDemand,
		Periodic
	};

	struct CapturedFrame
	{
		UINT width = 0;
		UINT height = 0;
		UINT rowPitch = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint64_t id = 0;
		std::chrono::steady_clock::time_point timestamp;
		// Owned, tightly packed rows in the native swap-chain channel order.
		std::vector<std::byte> pixels;
	};

	class D3D12FrameCapture
	{
	public:
		static constexpr std::size_t SlotCount = 3;

		D3D12FrameCapture();
		~D3D12FrameCapture();
		D3D12FrameCapture(const D3D12FrameCapture&) = delete;
		D3D12FrameCapture& operator=(const D3D12FrameCapture&) = delete;

		// The caller supplies the direct queue associated with this swap chain.
		// Stop both callbacks before Initialize or Close. Call Close before ResizeBuffers
		// or unload, outside the presentation callback and loader lock.
		HRESULT Initialize(IDXGISwapChain3& swapChain, ID3D12CommandQueue& presentQueue);
		HRESULT Close(std::chrono::milliseconds timeout) noexcept;

		void SetMode(CaptureMode mode) noexcept;
		void SetInterval(std::chrono::milliseconds interval) noexcept;
		// Coalesces outstanding requests. In OnDemand mode this also acts as one-shot.
		void RequestCapture() noexcept;

		// Call on the present path with the current back buffer in PRESENT state,
		// before submitting any overlay work. S_FALSE means the frame was skipped.
		HRESULT TryCapture() noexcept;

		// Call on a consumer thread. S_FALSE leaves the output unchanged.
		// The newest completed frame is transferred and older completed frames are discarded.
		HRESULT TryReadLatest(CapturedFrame& frame);

	private:
		struct State;
		std::unique_ptr<State> state_;
		std::atomic<CaptureMode> mode_{CaptureMode::Disabled};
		std::atomic<std::chrono::milliseconds::rep> intervalMs_{200};
		std::atomic<bool> requested_{false};
		std::uint64_t nextFrameId_ = 1;
	};
}
