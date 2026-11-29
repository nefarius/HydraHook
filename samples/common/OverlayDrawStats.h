#pragma once

#include <windows.h>
#include <HydraHook/Engine/HydraHookCore.h>

#include <array>
#include <atomic>

namespace hydrahook::samples
{
	enum class OverlayDrawResult
	{
		Submitted, GpuBusy, WorkerBusy, Inactive, QueueUnavailable, Hidden, GraphicsError, SignalFailed, Count
	};

	class OverlayDrawStats
	{
	public:
		explicit OverlayDrawStats(const char* name) : name_(name) {}

		void Record(OverlayDrawResult result)
		{
			counts_[static_cast<unsigned>(result)].fetch_add(1, std::memory_order_relaxed);
			total_.fetch_add(1, std::memory_order_relaxed);
		}

		void MaybeLog()
		{
			const auto total = total_.load(std::memory_order_relaxed);
			auto last = lastLogged_.load(std::memory_order_relaxed);
			if (total - last < 256)
				return;
			if (!lastLogged_.compare_exchange_strong(last, total, std::memory_order_relaxed))
				return;

			std::array<unsigned, static_cast<unsigned>(OverlayDrawResult::Count)> interval{};
			for (unsigned i = 0; i < interval.size(); ++i)
				interval[i] = counts_[i].exchange(0, std::memory_order_relaxed);
			HydraHookEngineLogInfo(
				"%s D3D12 overlay draws: submitted=%u gpu-busy=%u worker-busy=%u inactive=%u queue=%u hidden=%u graphics-error=%u signal-failed=%u",
				name_, interval[0], interval[1], interval[2], interval[3], interval[4], interval[5], interval[6], interval[7]);
		}

	private:
		const char* name_;
		std::atomic<unsigned> total_{};
		std::atomic<unsigned> lastLogged_{};
		std::array<std::atomic<unsigned>, static_cast<unsigned>(OverlayDrawResult::Count)> counts_{};
	};
}
