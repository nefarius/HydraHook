#include "Overlay.h"

#include "vision/LockInterface.h"

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

namespace locksmith
{
	using Microsoft::WRL::ComPtr;
	using hydrahook::samples::OverlayDrawResult;

	namespace
	{
		struct ContextScope
		{
			explicit ContextScope(ImGuiContext* context) : previous(ImGui::GetCurrentContext())
			{
				ImGui::SetCurrentContext(context);
			}

			~ContextScope()
			{
				ImGui::SetCurrentContext(previous);
			}

			ImGuiContext* previous;
		};

		void DrawHint(const LearningView& view, bool automatic)
		{
			auto* draw = ImGui::GetForegroundDrawList();
			constexpr ImU32 accent = IM_COL32(255, 208, 118, 255);
			char title[64]{};
			char instruction[80]{};
			if (view.hint)
			{
				const auto& hint = *view.hint;
				const auto center = vision::PinCenter(view.plateCount, hint.plate);
				const ImVec2 pin(static_cast<float>(center.x), static_cast<float>(center.y));
				draw->AddCircle(pin, 13.0f, IM_COL32(0, 0, 0, 240), 0, 5.0f);
				draw->AddCircle(pin, 13.0f, accent, 0, 2.5f);
				const float direction = hint.key == 'A' ? -1.0f : 1.0f;
				const ImVec2 tail(pin.x + direction * 17, pin.y + direction * 10);
				const ImVec2 tip(pin.x + direction * 41, pin.y + direction * 23);
				draw->AddLine(tail, tip, accent, 3.0f);
				draw->AddTriangleFilled(tip, {tip.x - direction * 15, tip.y + direction * 1},
					{tip.x - direction * 7, tip.y - direction * 13}, accent);
				if (hint.remaining > 0)
					std::snprintf(title, sizeof(title), "Plate %zu  |  %zu move%s left",
						hint.plate + 1, hint.remaining, hint.remaining == 1 ? "" : "s");
				else
					std::snprintf(title, sizeof(title), "Learn plate %zu  |  %zu/%zu effects", hint.plate + 1, view.learned, view.plateCount * 2);
				if (hint.selected == hint.plate)
					std::snprintf(instruction, sizeof(instruction), "Tap %c", hint.key);
				else
				{
					const bool upwards = hint.selected > hint.plate;
					const auto distance = upwards ? hint.selected - hint.plate : hint.plate - hint.selected;
					std::snprintf(instruction, sizeof(instruction), "%c x%zu, then %c", upwards ? 'W' : 'S', distance, hint.key);
				}
			}
			else
			{
				std::snprintf(title, sizeof(title), "Learning  |  %zu/%zu effects", view.learned, view.plateCount * 2);
				std::snprintf(instruction, sizeof(instruction), "%s", view.settling ? "Waiting for plates" : "No move found");
			}
			draw->AddRectFilled({1150, 790}, {1457, 878}, IM_COL32(18, 16, 12, 225), 5);
			draw->AddRectFilled({1150, 790}, {1154, 878}, accent, 2);
			draw->AddText(nullptr, 20.0f, {1168, 803}, IM_COL32(242, 236, 220, 255), title);
			draw->AddText(nullptr, 23.0f, {1168, 831}, accent, instruction);
			draw->AddText(nullptr, 15.0f, {1168, 856}, IM_COL32(242, 236, 220, 255),
				automatic ? "Auto on  |  Ctrl+Shift+F8 to stop" : "Ctrl+Shift + F8 auto / F7 resume");
		}
	}

	struct Overlay::Renderer
	{
		ComPtr<ID3D12Device> device;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		ComPtr<ID3D12DescriptorHeap> textures;
		ComPtr<ID3D12DescriptorHeap> target;
		ComPtr<ID3D12Resource> inFlight;
		ComPtr<ID3D12Fence> fence;
		ImGuiContext* context = nullptr;
		std::uint64_t submitted = 0;
		bool pendingSignal = false;
		bool backendReady = false;

		~Renderer()
		{
			if (context)
			{
				ContextScope active(context);
				if (backendReady)
					ImGui_ImplDX12_Shutdown();
				ImGui::DestroyContext(context);
			}
		}
	};

	Overlay::Overlay() = default;
	Overlay::~Overlay()
	{
		if (!Close())
			(void)renderer_.release();
	}

	bool Overlay::Initialize(IDXGISwapChain3& chain, ID3D12CommandQueue& queue)
	{
		if (renderer_)
			return false;
		auto renderer = std::make_unique<Renderer>();
		renderer->queue = &queue;
		DXGI_SWAP_CHAIN_DESC1 desc{};
		if (FAILED(chain.GetDesc1(&desc)) || desc.Width != vision::CalibratedWidth ||
			desc.Height != vision::CalibratedHeight ||
			FAILED(chain.GetDevice(IID_PPV_ARGS(&renderer->device))))
			return false;

		auto* device = renderer->device.Get();
		D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&renderer->target))))
			return false;
		heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&renderer->textures))) ||
			FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&renderer->allocator))) ||
			FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, renderer->allocator.Get(),
				nullptr, IID_PPV_ARGS(&renderer->list))) ||
			FAILED(renderer->list->Close()) ||
			FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&renderer->fence))))
			return false;

		ContextScope restore(ImGui::GetCurrentContext());
		renderer->context = ImGui::CreateContext();
		ImGui::SetCurrentContext(renderer->context);
		auto& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.LogFilename = nullptr;

		ImGui_ImplDX12_InitInfo init{};
		init.Device = device;
		init.CommandQueue = &queue;
		init.NumFramesInFlight = 1;
		init.RTVFormat = desc.Format;
		init.SrvDescriptorHeap = renderer->textures.Get();
		init.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
			D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
		{
			*cpu = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
			*gpu = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart();
		};
		init.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE,
			D3D12_GPU_DESCRIPTOR_HANDLE) {};
		renderer->backendReady = ImGui_ImplDX12_Init(&init);
		if (!renderer->backendReady || !ImGui_ImplDX12_CreateDeviceObjects())
			return false;
		renderer_ = std::move(renderer);
		return true;
	}

	OverlayDrawResult Overlay::Draw(IDXGISwapChain3& chain, const LearningView& view, bool automatic)
	{
		auto& r = *renderer_;
		const auto completed = r.fence->GetCompletedValue();
		if (completed == UINT64_MAX)
			return OverlayDrawResult::GraphicsError;
		if (r.pendingSignal)
			return OverlayDrawResult::SignalFailed;
		if (completed < r.submitted)
			return OverlayDrawResult::GpuBusy;
		r.inFlight.Reset();
		ComPtr<ID3D12Resource> buffer;
		if (FAILED(chain.GetBuffer(chain.GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) ||
			FAILED(r.allocator->Reset()) || FAILED(r.list->Reset(r.allocator.Get(), nullptr)))
			return OverlayDrawResult::GraphicsError;

		ContextScope active(r.context);
		auto& io = ImGui::GetIO();
		io.DisplaySize = {static_cast<float>(vision::CalibratedWidth), static_cast<float>(vision::CalibratedHeight)};
		io.DeltaTime = 1.0f / 60.0f;
		ImGui_ImplDX12_NewFrame();
		ImGui::NewFrame();
		DrawHint(view, automatic);
		ImGui::Render();

		const auto target = r.target->GetCPUDescriptorHandleForHeapStart();
		r.device->CreateRenderTargetView(buffer.Get(), nullptr, target);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
		r.list->ResourceBarrier(1, &barrier);
		r.list->OMSetRenderTargets(1, &target, FALSE, nullptr);
		ID3D12DescriptorHeap* heaps[]{r.textures.Get()};
		r.list->SetDescriptorHeaps(1, heaps);
		ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), r.list.Get());
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		r.list->ResourceBarrier(1, &barrier);
		if (FAILED(r.list->Close()))
			return OverlayDrawResult::GraphicsError;
		r.inFlight = std::move(buffer);
		ID3D12CommandList* lists[]{r.list.Get()};
		r.queue->ExecuteCommandLists(1, lists);
		r.pendingSignal = FAILED(r.queue->Signal(r.fence.Get(), ++r.submitted));
		return r.pendingSignal ? OverlayDrawResult::SignalFailed : OverlayDrawResult::Submitted;
	}

	bool Overlay::Close(std::chrono::milliseconds timeout)
	{
		if (!renderer_)
			return true;
		auto& r = *renderer_;
		if (r.pendingSignal && SUCCEEDED(r.device->GetDeviceRemovedReason()))
		{
			if (FAILED(r.queue->Signal(r.fence.Get(), r.submitted)))
				return false;
			r.pendingSignal = false;
		}
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (r.fence->GetCompletedValue() < r.submitted && SUCCEEDED(r.device->GetDeviceRemovedReason()))
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		renderer_.reset();
		return true;
	}
}
