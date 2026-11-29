#include <HydraHook/Engine/HydraHookD3D12Readback.h>
#include "../../samples/common/D3D12OverlayFrames.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace
{
	using Microsoft::WRL::ComPtr;
	using namespace std::chrono_literals;
	using Clock = std::chrono::steady_clock;

	void Check(bool condition, const char* message)
	{
		if (!condition)
		{
			std::fprintf(stderr, "FAIL: %s\n", message);
			std::exit(1);
		}
	}

	void Require(HRESULT hr, const char* message)
	{
		if (FAILED(hr))
		{
			std::fprintf(stderr, "FAIL: %s (0x%08lX)\n", message, static_cast<unsigned long>(hr));
			std::exit(1);
		}
	}

	struct DrawCommands
	{
		ComPtr<ID3D12Resource> backBuffer;
		ComPtr<ID3D12DescriptorHeap> descriptors;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
	};

	struct Host
	{
		HWND window = nullptr;
		ComPtr<IDXGIFactory4> factory;
		ComPtr<ID3D12Device> device;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<IDXGISwapChain3> swapChain;

		Host()
		{
			window = CreateWindowExW(0, L"STATIC", L"HydraHook D3D12 Capture Test", WS_OVERLAPPEDWINDOW,
				0, 0, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			Check(window != nullptr, "hidden host window");

			ComPtr<IDXGIAdapter> warp;
			Require(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "DXGI factory");
			Require(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP adapter");
			Require(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12 WARP");

			D3D12_COMMAND_QUEUE_DESC queueDesc{};
			queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			Require(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "present queue");

			CreateSwapChain();
		}

		void CreateSwapChain()
		{
			DXGI_SWAP_CHAIN_DESC1 desc{};
			desc.Width = 71;
			desc.Height = 39;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.BufferCount = 2;
			desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			ComPtr<IDXGISwapChain1> base;
			Require(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &base),
				"host swap chain");
			Require(base.As(&swapChain), "swap chain current-buffer interface");
		}

		~Host()
		{
			swapChain.Reset();
			DestroyWindow(window);
		}

		DrawCommands Draw(bool overlay) const
		{
			DrawCommands commands;
			Require(swapChain->GetBuffer(swapChain->GetCurrentBackBufferIndex(),
				IID_PPV_ARGS(&commands.backBuffer)), "get active back buffer");
			Require(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
				IID_PPV_ARGS(&commands.allocator)), "draw allocator");
			Require(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commands.allocator.Get(),
				nullptr, IID_PPV_ARGS(&commands.list)), "draw command list");

			D3D12_DESCRIPTOR_HEAP_DESC heap{};
			heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			heap.NumDescriptors = 1;
			Require(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&commands.descriptors)), "draw RTV heap");
			const auto target = commands.descriptors->GetCPUDescriptorHandleForHeapStart();
			device->CreateRenderTargetView(commands.backBuffer.Get(), nullptr, target);

			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition = {commands.backBuffer.Get(), 0,
				D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
			commands.list->ResourceBarrier(1, &barrier);
			const auto size = commands.backBuffer->GetDesc();
			const auto width = static_cast<LONG>(size.Width);
			const auto height = static_cast<LONG>(size.Height);
			const D3D12_RECT bottom{0, height / 2, width, height};
			constexpr float red[]{1, 0, 0, 1};
			constexpr float blue[]{0, 0, 1, 1};
			constexpr float green[]{0, 1, 0, 1};
			commands.list->ClearRenderTargetView(target, overlay ? green : red, 0, nullptr);
			if (!overlay)
				commands.list->ClearRenderTargetView(target, blue, 1, &bottom);
			barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			commands.list->ResourceBarrier(1, &barrier);
			Require(commands.list->Close(), "close draw command list");
			ID3D12CommandList* lists[]{commands.list.Get()};
			queue->ExecuteCommandLists(1, lists);
			return commands;
		}

		ComPtr<ID3D12Fence> MakeFence() const
		{
			ComPtr<ID3D12Fence> fence;
			Require(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "host fence");
			return fence;
		}

		void FinishGpuWork() const
		{
			const auto fence = MakeFence();
			Require(queue->Signal(fence.Get(), 1), "signal host queue");
			const auto deadline = Clock::now() + 10s;
			while (fence->GetCompletedValue() == 0 && Clock::now() < deadline)
				std::this_thread::sleep_for(1ms);
			Check(fence->GetCompletedValue() == 1, "host queue completed");
		}
	};

	void CheckPattern(const HYDRAHOOK_D3D12_READBACK_FRAME& frame, UINT width, UINT height, DXGI_FORMAT format)
	{
		const UINT pixelSize = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
		Check(frame.Width == width && frame.Height == height && frame.RowPitch == width * pixelSize &&
			frame.Format == format, "captured dimensions, row pitch and format");
		Check(frame.Pixels != nullptr, "owned pixels");
		const bool bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM;
		for (UINT y = 0; y < height; ++y)
		{
			const bool red = y < height / 2;
			std::array<std::byte, 8> expected{};
			if (format == DXGI_FORMAT_R16G16B16A16_FLOAT)
			{
				expected[red ? 1 : 5] = std::byte{0x3c};
				expected[7] = std::byte{0x3c};
			}
			else if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
			{
				if (red)
					expected = {std::byte{0xff}, std::byte{0x03}, std::byte{0}, std::byte{0xc0}};
				else
					expected = {std::byte{0}, std::byte{0}, std::byte{0xf0}, std::byte{0xff}};
			}
			else
			{
				expected[red != bgra ? 0 : 2] = std::byte{255};
				expected[3] = std::byte{255};
			}
			for (UINT x = 0; x < width; ++x)
			{
				const auto offset = static_cast<std::size_t>(y) * frame.RowPitch + x * pixelSize;
				for (std::size_t channel = 0; channel < pixelSize; ++channel)
					Check(frame.Pixels[offset + channel] == std::to_integer<BYTE>(expected[channel]), "pixel channel and row order");
			}
		}
	}

	HRESULT CreateReadback(const Host& host, PHYDRAHOOK_D3D12_READBACK* capture)
	{
		ComPtr<ID3D12Resource> buffer;
		Require(host.swapChain->GetBuffer(host.swapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)),
			"get readback source description");
		const auto desc = buffer->GetDesc();
		return HydraHookD3D12ReadbackCreate(host.queue.Get(), &desc, capture);
	}

	HRESULT Submit(const Host& host, PHYDRAHOOK_D3D12_READBACK capture, ID3D12CommandQueue* queue)
	{
		ComPtr<ID3D12Resource> buffer;
		const HRESULT hr = host.swapChain->GetBuffer(host.swapChain->GetCurrentBackBufferIndex(),
			IID_PPV_ARGS(&buffer));
		return FAILED(hr) ? hr : HydraHookD3D12ReadbackTrySubmit(capture, buffer.Get(), queue);
	}

	void TestRegionCapture(Host& host)
	{
		const auto draw = host.Draw(false);
		const auto desc = draw.backBuffer->GetDesc();
		constexpr RECT region{5, 23, 42, 39};
		PHYDRAHOOK_D3D12_READBACK capture = nullptr;
		constexpr RECT empty{5, 6, 5, 8};
		constexpr RECT outside{5, 23, 72, 39};
		Check(HydraHookD3D12ReadbackCreateRegion(host.queue.Get(), &desc, &empty, &capture) == E_INVALIDARG &&
			!capture, "empty crop is rejected");
		Check(HydraHookD3D12ReadbackCreateRegion(host.queue.Get(), &desc, &outside, &capture) == E_INVALIDARG &&
			!capture, "out of bounds crop is rejected");
		Require(HydraHookD3D12ReadbackCreateRegion(host.queue.Get(), &desc, &region, &capture),
			"create regional readback");
		Check(Submit(host, capture, host.queue.Get()) == S_OK, "submit full back buffer for regional copy");
		host.FinishGpuWork();
		HYDRAHOOK_D3D12_READBACK_FRAME frame{};
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &frame) == S_OK, "poll regional copy");
		Check(frame.Width == 37 && frame.Height == 16 && frame.RowPitch == 148 &&
			frame.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "regional copy dimensions and packed pitch");
		for (UINT y = 0; y < frame.Height; ++y)
		{
			for (UINT x = 0; x < frame.Width; ++x)
			{
				const auto* pixel = frame.Pixels + y * frame.RowPitch + 4 * x;
				Check(pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 255 && pixel[3] == 255,
					"nonzero source origin captures the blue bottom half");
			}
		}
		HydraHookD3D12ReadbackReleaseFrame(&frame);
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "destroy regional capture");
	}

	void TestBoundedCapture(Host& host, PHYDRAHOOK_D3D12_READBACK& capture)
	{
		Check(HydraHookD3D12ReadbackTrySubmit(nullptr, nullptr, host.queue.Get()) == E_INVALIDARG, "submit rejects null session");
		Require(CreateReadback(host, &capture), "initialize capture");
		ComPtr<ID3D12CommandQueue> otherQueue;
		const auto queueDesc = host.queue->GetDesc();
		Require(host.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&otherQueue)), "second queue on same device");
		Check(Submit(host, capture, otherQueue.Get()) == S_FALSE, "skip a different presentation queue");
		const auto gate = host.MakeFence();
		Require(host.queue->Wait(gate.Get(), 1), "hold GPU queue");
		const auto draw = host.Draw(false);

		// All submissions and polling below must return while the GPU cannot advance.
		for (std::size_t index = 0; index < 3; ++index)
		{
			Check(Submit(host, capture, host.queue.Get()) == S_OK, "submit into a free ring slot");
		}
		Check(Submit(host, capture, host.queue.Get()) == S_FALSE, "full ring skips capture");
		HYDRAHOOK_D3D12_READBACK_FRAME unread{};
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &unread) == S_FALSE && unread.Id == 0, "pending GPU frames are not mapped");
		Check(HydraHookD3D12ReadbackDestroy(&capture, 0) == HRESULT_FROM_WIN32(WAIT_TIMEOUT), "close preserves an in-flight generation");
		const auto overlay = host.Draw(true);
		Require(gate->Signal(1), "release GPU queue");
		Require(host.swapChain->Present(0, 0), "present the composited frame");
		host.FinishGpuWork();

		const auto reclaimGate = host.MakeFence();
		Require(host.queue->Wait(reclaimGate.Get(), 1), "hold GPU queue during reclaim submit");
		Check(Submit(host, capture, host.queue.Get()) == S_OK,
			"completed slots are reclaimed without a consumer");
		HYDRAHOOK_D3D12_READBACK_FRAME beforeOverlay{};
		std::jthread worker([&]
		{
			Check(HydraHookD3D12ReadbackTryReadLatest(capture, &beforeOverlay) == S_OK, "consumer reads newest completed frame");
			Check(HydraHookD3D12ReadbackTryReadLatest(capture, &unread) == S_FALSE, "consumer drops older completed frames");
		});
		worker.join();
		Check(beforeOverlay.Id == 3, "newest completed frame is kept while the reclaimed slot is still in flight");
		CheckPattern(beforeOverlay, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);
		Require(reclaimGate->Signal(1), "release GPU after reading the kept frame");

		const auto nextDraw = host.Draw(false);
		Check(Submit(host, capture, host.queue.Get()) == S_OK, "submissions resume after the consumer frees slots");
		Require(host.swapChain->Present(0, 0), "present the next back buffer");
		host.FinishGpuWork();
		HYDRAHOOK_D3D12_READBACK_FRAME next{};
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &next) == S_OK && next.Id > beforeOverlay.Id &&
			next.TimestampQpc >= beforeOverlay.TimestampQpc, "monotonic frame identity and timestamp");
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &next) == E_INVALIDARG,
			"poll never overwrites a live CPU frame");
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "drain the session while the CPU owns frames");
		Check(capture == nullptr, "destroy clears the session handle");
		CheckPattern(next, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);
		CheckPattern(beforeOverlay, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);
		HydraHookD3D12ReadbackReleaseFrame(&next);
		HydraHookD3D12ReadbackReleaseFrame(&beforeOverlay);
		Check(!next.Pixels && !beforeOverlay.Pixels, "release clears the frame");
	}

	void TestConcurrentSubmitAndRead(Host& host)
	{
		PHYDRAHOOK_D3D12_READBACK capture = nullptr;
		Require(CreateReadback(host, &capture), "create concurrent capture");
		{
			const auto draw = host.Draw(false);
			Check(Submit(host, capture, host.queue.Get()) == S_OK, "seed a completed frame");
			host.FinishGpuWork();
		}
		std::atomic<int> reads{0};
		std::atomic<int> submits{0};
		std::atomic<bool> stop{false};
		std::jthread reader([&]
		{
			const auto deadline = Clock::now() + 10s;
			while (!stop.load(std::memory_order_relaxed) && Clock::now() < deadline)
			{
				HYDRAHOOK_D3D12_READBACK_FRAME frame{};
				if (HydraHookD3D12ReadbackTryReadLatest(capture, &frame) == S_OK)
				{
					reads.fetch_add(1);
					HydraHookD3D12ReadbackReleaseFrame(&frame);
				}
				else
					std::this_thread::yield();
			}
		});
		{
			const auto deadline = Clock::now() + 10s;
			while (reads.load(std::memory_order_relaxed) == 0 && Clock::now() < deadline)
				std::this_thread::sleep_for(1ms);
		}
		Check(reads.load() > 0, "reader consumed the seeded frame before concurrent submits");
		const int seededReads = reads.load(std::memory_order_relaxed);
		bool copiedDuringSubmit = false;
		for (int i = 0; i < 40; ++i)
		{
			const auto draw = host.Draw(false);
			const HRESULT submitted = Submit(host, capture, host.queue.Get());
			if (submitted == S_OK)
				submits.fetch_add(1);
			host.FinishGpuWork();
			if (submitted == S_OK && !copiedDuringSubmit)
			{
				const auto deadline = Clock::now() + 10s;
				while (reads.load(std::memory_order_relaxed) <= seededReads && Clock::now() < deadline)
					std::this_thread::sleep_for(1ms);
				copiedDuringSubmit = reads.load(std::memory_order_relaxed) > seededReads;
			}
		}
		stop.store(true, std::memory_order_relaxed);
		reader.join();
		Check(submits.load() > 0, "TrySubmit succeeds while a consumer copies");
		Check(copiedDuringSubmit, "TryReadLatest copies while Present submits");
		HYDRAHOOK_D3D12_READBACK_FRAME surviving{};
		const HRESULT survivingHr = HydraHookD3D12ReadbackTryReadLatest(capture, &surviving);
		Check((survivingHr == S_OK && surviving.Pixels) || (survivingHr == S_FALSE && !surviving.Pixels),
			"final poll after concurrent work");
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "destroy after concurrent submit and read");
		if (surviving.Pixels)
		{
			HydraHookD3D12ReadbackReleaseFrame(&surviving);
			Check(!surviving.Pixels, "frame outlives HydraHookD3D12ReadbackDestroy");
		}
	}

	void TestOverlayFrames(Host& host)
	{
		using hydrahook::samples::D3D12OverlayFrames;
		using hydrahook::samples::OverlayDrawResult;
		D3D12OverlayFrames frames;
		Check(frames.Initialize(host.device.Get(), host.queue.Get()), "initialize overlay frame resources");
		ComPtr<ID3D12Resource> buffer;
		Require(host.swapChain->GetBuffer(host.swapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)),
			"get overlay target");
		const auto gate = host.MakeFence();
		Require(host.queue->Wait(gate.Get(), 1), "stall overlay queue");
		ID3D12GraphicsCommandList* list = nullptr;
		D3D12_CPU_DESCRIPTOR_HANDLE target{};
		for (UINT index = 0; index < D3D12OverlayFrames::Count; ++index)
		{
			Check(frames.Begin(buffer.Get(), list, target) == OverlayDrawResult::Submitted, "overlay uses an idle slot");
			Check(frames.Submit(buffer.Get()) == OverlayDrawResult::Submitted, "queue an overlay slot without waiting");
		}
		Check(frames.Begin(buffer.Get(), list, target) == OverlayDrawResult::GpuBusy, "overlay skips when every slot is live");
		Check(!frames.Wait(0ms), "zero-timeout drain leaves outstanding resources intact");
		Require(gate->Signal(1), "release the overlay queue");
		Check(frames.Wait(2s), "drain all overlay slots");
		Check(frames.Begin(buffer.Get(), list, target) == OverlayDrawResult::Submitted, "reuse a retired overlay slot");
		Check(frames.Submit(buffer.Get()) == OverlayDrawResult::Submitted, "submit after overlay recovery");
		Check(frames.Wait(2s), "drain recovered overlay");
	}

	void TestSwapChainReplacement(Host& host, PHYDRAHOOK_D3D12_READBACK& capture)
	{
		Require(CreateReadback(host, &capture), "create readback before replacing the chain");
		{
			const auto draw = host.Draw(false);
			Require(Submit(host, capture, host.queue.Get()), "submit from the original chain");
			host.FinishGpuWork();
		}
		HYDRAHOOK_D3D12_READBACK_FRAME frame{};
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &frame) == S_OK, "poll original chain");
		host.swapChain.Reset();
		host.CreateSwapChain();
		{
			const auto draw = host.Draw(false);
			Check(Submit(host, capture, host.queue.Get()) == S_OK, "submit from the replacement chain");
			host.FinishGpuWork();
		}
		HydraHookD3D12ReadbackReleaseFrame(&frame);
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "drain replacement capture");
	}

	void TestResize(Host& host, PHYDRAHOOK_D3D12_READBACK& capture)
	{
		constexpr std::array formats{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
			DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
		UINT size = 75;
		for (DXGI_FORMAT format : formats)
		{
			size += 4;
			Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "close before resize");
			Require(host.swapChain->ResizeBuffers(0, size, size - 6, format, 0), "resize buffers");
			Require(CreateReadback(host, &capture), "restart capture after resize");
			const auto draw = host.Draw(false);
			Require(Submit(host, capture, host.queue.Get()), "submit first frame after resize");
			Require(host.swapChain->Present(0, 0), "present resized buffer");
			host.FinishGpuWork();
			HYDRAHOOK_D3D12_READBACK_FRAME frame{};
			Check(HydraHookD3D12ReadbackTryReadLatest(capture, &frame) == S_OK, "consume after resize");
			CheckPattern(frame, size, size - 6, format);
			HydraHookD3D12ReadbackReleaseFrame(&frame);
		}
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "close after repeated resizes");
		HYDRAHOOK_D3D12_READBACK_FRAME frame{};
		Check(HydraHookD3D12ReadbackTryReadLatest(capture, &frame) == E_INVALIDARG, "closed capture exposes no stale frames");
	}

	void TestDeviceRemoval(Host& host, PHYDRAHOOK_D3D12_READBACK& capture)
	{
		ComPtr<ID3D12Device5> removable;
		Require(host.device.As(&removable), "device removal test interface");
		Require(CreateReadback(host, &capture), "initialize before device removal");
		Check(Submit(host, capture, host.queue.Get()) == S_OK, "submit frame before device removal");
		removable->RemoveDevice();
		const auto deadline = Clock::now() + 10s;
		while (SUCCEEDED(removable->GetDeviceRemovedReason()) && Clock::now() < deadline)
			std::this_thread::sleep_for(1ms);
		Check(FAILED(removable->GetDeviceRemovedReason()), "forced device removal");
		HYDRAHOOK_D3D12_READBACK_FRAME frame{};
		Check(FAILED(HydraHookD3D12ReadbackTryReadLatest(capture, &frame)) && frame.Id == 0, "lost device does not publish frames");
		Check(FAILED(Submit(host, capture, host.queue.Get())), "lost device rejects further captures");
		Require(HydraHookD3D12ReadbackDestroy(&capture, 2000), "release capture on device removal");
	}
}

int main()
{
	Host host;
	PHYDRAHOOK_D3D12_READBACK capture = nullptr;
	TestBoundedCapture(host, capture);
	TestConcurrentSubmitAndRead(host);
	TestRegionCapture(host);
	TestOverlayFrames(host);
	TestSwapChainReplacement(host, capture);
	TestResize(host, capture);
	TestDeviceRemoval(host, capture);
	std::puts("D3D12 WARP frame capture tests passed");
}
