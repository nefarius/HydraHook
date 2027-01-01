#pragma once

#include "Guidance.h"

#include <algorithm>
#include <chrono>

namespace locksmith
{
	// Display-only progress. No key instruction, confirmation or expected move
	// can flow from this cache back into the learner or automatic input.
	struct OverlayProgress
	{
		std::size_t plateCount;
		std::size_t learned;
		std::size_t remaining;
		struct Marker
		{
			std::size_t plate;
			bool left;
		};
		std::optional<Marker> marker;
		bool broken;

		bool Waiting(const std::optional<LearningView>& live) const
		{
			return !live || live->settling || broken;
		}
	};

	class OverlayState
	{
	public:
		using Time = std::chrono::steady_clock::time_point;

		void Observe(const vision::Reading& reading, const std::optional<LearningView>& live,
			Time captured, bool broke, bool replacing)
		{
			using vision::Status;
			// A confirmed replacement may outlast the cached marker. Never
			// republish instructions until auto mode finishes recovery.
			recovering_ = replacing && (broke || recovering_);
			if (reading.status == Status::UnsupportedFrame ||
				(reading.status == Status::NoMatch && !reading.pickCounter) ||
				(reading.status == Status::Recognized && !live && !replacing &&
					std::ranges::all_of(reading.positions, [](Position pin) { return pin == 0; })))
			{
				progress_.reset();
				return;
			}
			if (progress_ && (captured >= expires_ || (progress_->broken && !recovering_) ||
				(reading.status == Status::Recognized && reading.positions.size() != progress_->plateCount)))
				progress_.reset();

			if (recovering_)
			{
				if (live || reading.pickCounter || reading.status == Status::Recognized)
				{
					progress_ = OverlayProgress{live ? live->plateCount : reading.positions.size(), 0, 0, {}, true};
					expires_ = captured + Lifetime;
				}
				else
					progress_.reset();
				return;
			}
			if (live && !live->settling)
			{
				progress_ = OverlayProgress{live->plateCount, live->learned, 0, {}, false};
				if (live->hint)
				{
					progress_->marker = OverlayProgress::Marker{live->hint->plate, live->hint->key == 'A'};
					progress_->remaining = live->hint->remaining;
				}
				expires_ = captured + Lifetime;
			}
			else if (progress_)
			{
				progress_->broken = false;
				// A counter alone cannot keep an old marker alive indefinitely.
				if (live)
					expires_ = captured + Lifetime;
			}
		}

		const OverlayProgress* Visible(Time now) const
		{
			return progress_ && now < expires_ ? &*progress_ : nullptr;
		}

	private:
		static constexpr auto Lifetime = std::chrono::milliseconds(800);
		std::optional<OverlayProgress> progress_;
		Time expires_{};
		bool recovering_ = false;
	};
}
