#pragma once

#include <chrono>
#include <optional>

namespace locksmith
{
	// The worker updates lock tracking from captured frames. Present records
	// successful submissions so the interval adapts without resetting the timer.
	class CaptureCadence
	{
	public:
		using Time = std::chrono::steady_clock::time_point;

		bool Due(Time now) const
		{
			return !lastSubmission_ || now - *lastSubmission_ >= (lastLock_ ? TrackingInterval : IdleInterval);
		}

		void Submitted(Time now) { lastSubmission_ = now; }

		void Observe(Time captured, bool trackLock)
		{
			if (trackLock)
				lastLock_ = captured;
			else if (lastLock_ && captured - *lastLock_ >= TrackingGrace)
				lastLock_.reset();
		}

	private:
		static constexpr auto IdleInterval = std::chrono::seconds(2);
		static constexpr auto TrackingInterval = std::chrono::milliseconds(200);
		static constexpr auto TrackingGrace = std::chrono::seconds(1);

		std::optional<Time> lastSubmission_;
		std::optional<Time> lastLock_;
	};
}
