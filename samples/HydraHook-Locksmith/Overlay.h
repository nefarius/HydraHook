#pragma once

#include "OverlayState.h"
#include "../common/OverlayDrawStats.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include <chrono>
#include <memory>

namespace locksmith
{
	class Overlay
	{
	public:
		Overlay();
		~Overlay();
		bool Initialize(IDXGISwapChain3& chain, ID3D12CommandQueue& queue);
		bool Close(std::chrono::milliseconds timeout = std::chrono::milliseconds(1500));
		hydrahook::samples::OverlayDrawResult Draw(IDXGISwapChain3& chain, const OverlayProgress& progress, const std::optional<LearningView>& live, bool automatic);

	private:
		struct Renderer;
		std::unique_ptr<Renderer> renderer_;
	};
}
