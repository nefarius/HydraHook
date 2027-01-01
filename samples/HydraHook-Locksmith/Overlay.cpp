#include "Overlay.h"
#include "../common/D3D12OverlayFrames.h"

#include "vision/LockInterface.h"

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

namespace locksmith
{
	using Microsoft::WRL::ComPtr;
	using hydrahook::samples::OverlayDrawResult;
	using hydrahook::samples::D3D12OverlayFrames;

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

		void DrawHint(const OverlayProgress& progress, const std::optional<LearningView>& live, bool automatic)
		{
			auto* draw = ImGui::GetForegroundDrawList();
			constexpr ImU32 accent = IM_COL32(255, 208, 118, 255);
			char title[64]{};
			char instruction[80]{};
			const bool waiting = progress.Waiting(live);
			if (progress.marker)
			{
				const auto color = waiting ? IM_COL32(255, 208, 118, 95) : accent;
				const auto center = vision::PinCenter(progress.plateCount, progress.marker->plate);
				const ImVec2 pin(static_cast<float>(center.x), static_cast<float>(center.y));
				draw->AddCircle(pin, 13.0f, IM_COL32(0, 0, 0, waiting ? 80 : 240), 0, 5.0f);
				draw->AddCircle(pin, 13.0f, color, 0, 2.5f);
				const float direction = progress.marker->left ? -1.0f : 1.0f;
				const ImVec2 tail(pin.x + direction * 17, pin.y + direction * 10);
				const ImVec2 tip(pin.x + direction * 41, pin.y + direction * 23);
				draw->AddLine(tail, tip, color, 3.0f);
				draw->AddTriangleFilled(tip, {tip.x - direction * 15, tip.y + direction * 1},
					{tip.x - direction * 7, tip.y - direction * 13}, color);
			}
			const char* controls = automatic ? "Auto on  |  Ctrl+Shift+F8 to stop" : "Ctrl+Shift + F8 auto / F7 resume";
			if (waiting)
			{
				if (progress.broken)
					std::snprintf(title, sizeof(title), "Pick recovery");
				else if (progress.remaining)
					std::snprintf(title, sizeof(title), "Solving  |  %zu move%s left", progress.remaining,
						progress.remaining == 1 ? "" : "s");
				else
					std::snprintf(title, sizeof(title), "Learning  |  %zu/%zu effects", progress.learned, progress.plateCount * 2);
				std::snprintf(instruction, sizeof(instruction), "%s", progress.broken ? "Replacing broken pick" : "Waiting for plates");
				if (!automatic)
					controls = "Waiting for a stable reading";
			}
			else if (live->hint)
			{
				const auto& hint = *live->hint;
				if (hint.remaining > 0)
					std::snprintf(title, sizeof(title), "Plate %zu  |  %zu move%s left",
						hint.plate + 1, hint.remaining, hint.remaining == 1 ? "" : "s");
				else
					std::snprintf(title, sizeof(title), "Learn plate %zu  |  %zu/%zu effects", hint.plate + 1, live->learned, live->plateCount * 2);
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
				std::snprintf(title, sizeof(title), "Learning  |  %zu/%zu effects", live->learned, live->plateCount * 2);
				const char* message = "No move found";
				if (live->searchFailure == SolveStatus::BudgetExceeded)
					message = "Search limit reached";
				else if (live->searchFailure == SolveStatus::Unsolvable)
					message = "No route with learned effects";
				std::snprintf(instruction, sizeof(instruction), "%s", message);
			}
			if (!waiting)
			{
				if (live->confirmation != Confirmation::None)
				{
					std::snprintf(title, sizeof(title), "No icons lit | Training may be required");
					controls = live->confirmation == Confirmation::Resume ?
						"Ctrl+Shift+F7 again within 5s to resume" : "Ctrl+Shift+F8 again within 5s to proceed";
				}
				else if (live->canRetryProbes)
				{
					std::snprintf(instruction, sizeof(instruction), "No new moves");
					controls = "R to reset and retry  |  Picks at risk";
				}
				else if (live->allIconsDim && !automatic)
					controls = "No icons lit | Ctrl+Shift + F8 auto / F7 resume";
			}
			auto* font = ImGui::GetFont();
			constexpr float titleSize = 20.0f, instructionSize = 23.0f, controlsSize = 15.0f;
			const float textWidth = (std::max)({
				font->CalcTextSizeA(titleSize, FLT_MAX, 0, title).x,
				font->CalcTextSizeA(instructionSize, FLT_MAX, 0, instruction).x,
				font->CalcTextSizeA(controlsSize, FLT_MAX, 0, controls).x
			});
			constexpr float padding = 18.0f;
			const float width = (std::max)(307.0f, textWidth + 2.0f * padding);
			const float left = (std::min)(1150.0f, 1488.0f - width);
			const float textLeft = left + padding;
			draw->AddRectFilled({left, 790}, {left + width, 878}, IM_COL32(18, 16, 12, 225), 5);
			draw->AddRectFilled({left, 790}, {left + 4.0f, 878}, accent, 2);
			draw->AddText(font, titleSize, {textLeft, 803}, IM_COL32(242, 236, 220, 255), title);
			draw->AddText(font, instructionSize, {textLeft, 831}, accent, instruction);
			draw->AddText(font, controlsSize, {textLeft, 856}, IM_COL32(242, 236, 220, 255), controls);
		}
	}

	struct Overlay::Renderer
	{
		ComPtr<ID3D12Device> device;
		D3D12OverlayFrames frames;
		ComPtr<ID3D12DescriptorHeap> textures;
		ImGuiContext* context = nullptr;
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
		DXGI_SWAP_CHAIN_DESC1 desc{};
		if (FAILED(chain.GetDesc1(&desc)) || desc.Width != vision::CalibratedWidth ||
			desc.Height != vision::CalibratedHeight ||
			FAILED(chain.GetDevice(IID_PPV_ARGS(&renderer->device))))
			return false;

		auto* device = renderer->device.Get();
		D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
			D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
		if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&renderer->textures))) ||
			!renderer->frames.Initialize(device, &queue))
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
		init.NumFramesInFlight = D3D12OverlayFrames::Count;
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

	OverlayDrawResult Overlay::Draw(IDXGISwapChain3& chain, const OverlayProgress& progress, const std::optional<LearningView>& live, bool automatic)
	{
		auto& r = *renderer_;
		ComPtr<ID3D12Resource> buffer;
		if (FAILED(chain.GetBuffer(chain.GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))))
			return OverlayDrawResult::GraphicsError;
		ID3D12GraphicsCommandList* list = nullptr;
		D3D12_CPU_DESCRIPTOR_HANDLE target{};
		const auto result = r.frames.Begin(buffer.Get(), list, target);
		if (result != OverlayDrawResult::Submitted)
			return result;

		ContextScope active(r.context);
		auto& io = ImGui::GetIO();
		io.DisplaySize = {static_cast<float>(vision::CalibratedWidth), static_cast<float>(vision::CalibratedHeight)};
		io.DeltaTime = 1.0f / 60.0f;
		ImGui_ImplDX12_NewFrame();
		ImGui::NewFrame();
		DrawHint(progress, live, automatic);
		ImGui::Render();


		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
		list->ResourceBarrier(1, &barrier);
		list->OMSetRenderTargets(1, &target, FALSE, nullptr);
		ID3D12DescriptorHeap* heaps[]{r.textures.Get()};
		list->SetDescriptorHeaps(1, heaps);
		ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
		return r.frames.Submit(buffer.Get());
	}

	bool Overlay::Close(std::chrono::milliseconds timeout)
	{
		if (!renderer_)
			return true;
		if (!renderer_->frames.Wait(timeout))
			return false;
		renderer_.reset();
		return true;
	}
}
