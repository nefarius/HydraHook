#pragma once

#include "Guidance.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include <memory>

namespace locksmith
{
	class Overlay
	{
	public:
		Overlay();
		~Overlay();
		bool Initialize(IDXGISwapChain3& chain, ID3D12CommandQueue& queue);
		bool Close();
		void Draw(IDXGISwapChain3& chain, const LearningView& view, bool automatic);

	private:
		struct Renderer;
		std::unique_ptr<Renderer> renderer_;
	};
}
