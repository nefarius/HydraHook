#pragma once

#include <cstdint>
#include <optional>

namespace hydrahook::catalog
{
	// Caller serializes these operations. One worker consumes the latest
	// request. A rehook replaces the request, even while a read is in flight.
	template<class EntryType>
	class ReadQueue
	{
	public:
		std::optional<std::uint64_t> Request(bool enabled) noexcept
		{
			++generation_;
			pending_ = enabled;
			entry_.reset();
			if (enabled && !active_)
				return generation_;
			return std::nullopt;
		}

		std::optional<std::uint64_t> Claim() noexcept
		{
			if (!pending_ || active_)
				return std::nullopt;
			active_ = true;
			return generation_;
		}

		std::optional<std::uint64_t> Finish(std::uint64_t generation, std::optional<EntryType> entry) noexcept
		{
			if (pending_ && generation != generation_)
				return generation_;
			if (pending_)
				entry_ = entry;
			pending_ = false;
			active_ = false;
			return std::nullopt;
		}

		void StartFailed(std::uint64_t generation) noexcept
		{
			if (generation_ == generation && !active_)
				pending_ = false;
		}

		bool Pending() const noexcept { return pending_; }
		const std::optional<EntryType>& Entry() const noexcept { return entry_; }

	private:
		std::optional<EntryType> entry_;
		std::uint64_t generation_ = 0;
		bool pending_ = false;
		bool active_ = false;
	};
}
