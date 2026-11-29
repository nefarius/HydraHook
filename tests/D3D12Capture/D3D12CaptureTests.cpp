#include "../../samples/common/D3D12FrameCapture.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace
{
	using Microsoft::WRL::ComPtr;
	using namespace hydrahook::samples;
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
		ComPtr<ID3D12Device> device;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<IDXGISwapChain3> swapChain;

		Host()
		{
			window = CreateWindowExW(0, L"STATIC", L"HydraHook D3D12 Capture Test", WS_OVERLAPPEDWINDOW,
				0, 0, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
			Check(window != nullptr, "hidden host window");

			ComPtr<IDXGIFactory4> factory;
			ComPtr<IDXGIAdapter> warp;
			Require(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "DXGI factory");
			Require(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP adapter");
			Require(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12 WARP");

			D3D12_COMMAND_QUEUE_DESC queueDesc{};
			queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			Require(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "present queue");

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

	void CheckPattern(const CapturedFrame& frame, UINT width, UINT height, DXGI_FORMAT format)
	{
		const UINT pixelSize = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
		Check(frame.width == width && frame.height == height && frame.rowPitch == width * pixelSize &&
			frame.format == format, "captured dimensions, row pitch and format");
		Check(frame.pixels.size() == static_cast<std::size_t>(frame.rowPitch) * frame.height, "owned pixel count");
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
				const auto offset = static_cast<std::size_t>(y) * frame.rowPitch + x * pixelSize;
				for (std::size_t channel = 0; channel < pixelSize; ++channel)
					Check(frame.pixels[offset + channel] == expected[channel], "pixel channel and row order");
			}
		}
	}

	void TestBoundedCapture(Host& host, D3D12FrameCapture& capture)
	{
		Check(capture.TryCapture() == S_FALSE, "capture starts disabled");
		Require(capture.Initialize(*host.swapChain.Get(), *host.queue.Get()), "initialize capture");
		Check(capture.TryCapture() == S_FALSE, "disabled after initialization");

		capture.SetMode(CaptureMode::OnDemand);
		Check(capture.TryCapture() == S_FALSE, "on-demand capture requires a request");
		const auto gate = host.MakeFence();
		Require(host.queue->Wait(gate.Get(), 1), "hold GPU queue");
		const auto draw = host.Draw(false);

		// All submissions and polling below must return while the GPU cannot advance.
		for (std::size_t index = 0; index < D3D12FrameCapture::SlotCount; ++index)
		{
			capture.RequestCapture();
			Check(capture.TryCapture() == S_OK, "submit into a free ring slot");
		}
		capture.RequestCapture();
		Check(capture.TryCapture() == S_FALSE, "full ring skips capture");
		CapturedFrame unread;
		Check(capture.TryReadLatest(unread) == S_FALSE && unread.id == 0, "pending GPU frames are not mapped");
		Check(capture.Close(0ms) == HRESULT_FROM_WIN32(WAIT_TIMEOUT), "close preserves an in-flight generation");
		const auto overlay = host.Draw(true);
		Require(gate->Signal(1), "release GPU queue");
		Require(host.swapChain->Present(0, 0), "present the composited frame");
		host.FinishGpuWork();

		CapturedFrame beforeOverlay;
		std::jthread worker([&]
		{
			Check(capture.TryReadLatest(beforeOverlay) == S_OK, "consumer reads newest completed frame");
			Check(capture.TryReadLatest(unread) == S_FALSE, "consumer drops older completed frames");
		});
		worker.join();
		Check(beforeOverlay.id == D3D12FrameCapture::SlotCount, "newest of the readback ring");
		CheckPattern(beforeOverlay, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);

		const auto nextDraw = host.Draw(false);
		Check(capture.TryCapture() == S_OK, "a skipped one-shot is retried at the next present");
		Check(capture.TryCapture() == S_FALSE, "one-shot was consumed");
		Require(host.swapChain->Present(0, 0), "present the next back buffer");
		host.FinishGpuWork();
		CapturedFrame next;
		Check(capture.TryReadLatest(next) == S_OK && next.id > beforeOverlay.id &&
			next.timestamp >= beforeOverlay.timestamp, "monotonic frame identity and timestamp");
		CheckPattern(next, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);
		CheckPattern(beforeOverlay, 71, 39, DXGI_FORMAT_R8G8B8A8_UNORM);
	}

	void TestResize(Host& host, D3D12FrameCapture& capture)
	{
		constexpr std::array formats{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
			DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
		UINT size = 75;
		for (DXGI_FORMAT format : formats)
		{
			size += 4;
			Require(capture.Close(2s), "close before resize");
			Require(host.swapChain->ResizeBuffers(0, size, size - 6, format, 0), "resize buffers");
			Require(capture.Initialize(*host.swapChain.Get(), *host.queue.Get()), "restart capture after resize");
			capture.SetMode(CaptureMode::Periodic);
			capture.SetInterval(1h);
			const auto draw = host.Draw(false);
			Check(capture.TryCapture() == S_OK, "first periodic capture after restart");
			Check(capture.TryCapture() == S_FALSE, "periodic capture observes configured interval");
			capture.SetMode(CaptureMode::Disabled);
			capture.RequestCapture();
			Check(capture.TryCapture() == S_FALSE, "disabled mode overrides pending demand");
			capture.SetMode(CaptureMode::Periodic);
			Check(capture.TryCapture() == S_OK, "explicit demand overrides the period");
			Require(host.swapChain->Present(0, 0), "present resized buffer");
			host.FinishGpuWork();
			CapturedFrame frame;
			Check(capture.TryReadLatest(frame) == S_OK, "consume after resize");
			CheckPattern(frame, size, size - 6, format);
		}
		Require(capture.Close(2s), "close after repeated resizes");
		CapturedFrame frame;
		Check(capture.TryReadLatest(frame) == S_FALSE, "closed capture exposes no stale frames");
	}

	void TestDeviceRemoval(Host& host, D3D12FrameCapture& capture)
	{
		ComPtr<ID3D12Device5> removable;
		Require(host.device.As(&removable), "device removal test interface");
		Require(capture.Initialize(*host.swapChain.Get(), *host.queue.Get()), "initialize before device removal");
		capture.SetMode(CaptureMode::Periodic);
		Check(capture.TryCapture() == S_OK, "submit frame before device removal");
		removable->RemoveDevice();
		const auto deadline = Clock::now() + 10s;
		while (SUCCEEDED(removable->GetDeviceRemovedReason()) && Clock::now() < deadline)
			std::this_thread::sleep_for(1ms);
		Check(FAILED(removable->GetDeviceRemovedReason()), "forced device removal");
		CapturedFrame frame;
		Check(FAILED(capture.TryReadLatest(frame)) && frame.id == 0, "lost device does not publish frames");
		Check(FAILED(capture.TryCapture()), "lost device rejects further captures");
		Require(capture.Close(2s), "release capture on device removal");
	}
}

int main()
{
	Host host;
	D3D12FrameCapture capture;
	TestBoundedCapture(host, capture);
	TestResize(host, capture);
	TestDeviceRemoval(host, capture);
	std::puts("D3D12 WARP frame capture tests passed");
}
