#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <span>

namespace audio
{
	struct Stereo
	{
		float left{}, right{};
	};

	struct StreamBadge
	{
		uint32_t rate{};
		uint16_t channels{};
		uint8_t encoding{};
		bool exact{};
		bool operator==(const StreamBadge&) const = default;
	};

	struct StreamSource
	{
		uint64_t id{};
		StreamBadge badge{};
		bool recovered{};
		bool operator==(const StreamSource&) const = default;
	};

	// Monotonic unsigned indices wrap naturally. Publish a whole packet
	// at once; never overwrite unread frames if Present falls behind.
	template<uint32_t Capacity>
	class AudioRingBuffer
	{
		static_assert(Capacity && !(Capacity & (Capacity - 1)));
		static_assert(std::atomic<uint32_t>::is_always_lock_free);
		std::array<Stereo, Capacity> frames_{};
		std::array<StreamSource, Capacity> sources_{};
		std::atomic<uint32_t> read_{}, write_{}, dropped_{};

	public:
		template<class Source>
		void Produce(uint32_t count, Source source, StreamSource stream = {}) noexcept
		{
			const auto start = write_.load(std::memory_order_relaxed);
			const auto free = Capacity - (start - read_.load(std::memory_order_acquire));
			const auto accepted = count < free ? count : free;
			// DSP still processes the entire host buffer on overflow.
			for (uint32_t i = 0; i < count; ++i)
			{
				const Stereo frame = source(i);
				if (i < accepted)
				{
					const auto index = (start + i) & (Capacity - 1);
					frames_[index] = frame;
					sources_[index] = stream;
				}
			}
			write_.store(start + accepted, std::memory_order_release);
			if (count > accepted)
				dropped_.fetch_add(count - accepted, std::memory_order_relaxed);
		}

		uint32_t Drain(std::span<Stereo> output, StreamSource* stream = nullptr) noexcept
		{
			const auto start = read_.load(std::memory_order_relaxed);
			const auto available = write_.load(std::memory_order_acquire) - start;
			auto count = available < output.size() ? available : static_cast<uint32_t>(output.size());
			if (!count)
				return 0;
			const auto first = sources_[start & (Capacity - 1)];
			if (stream)
				*stream = first;
			for (uint32_t i = 0; i < count; ++i)
			{
				const auto index = (start + i) & (Capacity - 1);
				if (sources_[index] != first)
				{
					count = i;
					break;
				}
				output[i] = frames_[index];
			}
			read_.store(start + count, std::memory_order_release);
			return count;
		}

		uint32_t Dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
	};
}
