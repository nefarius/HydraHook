#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace audio
{
	// WASAPI requires a client to alternate Get/Release on the same thread.
	// Different clients may run concurrently. Never wait for a slot.
	class AudioBufferTracker
	{
		struct Slot
		{
			std::atomic<const void*> client{};
			uint64_t stream{};
			uint64_t packet{};
			unsigned char* data{};
			uint32_t capacity{};
		};
		std::array<Slot, 32> slots_{};

	public:
		void Begin(const void* client, uint64_t stream, uint64_t packet, unsigned char* data, uint32_t capacity) noexcept
		{
			if (!client)
				return;
			// A successful new acquisition supersedes any missed release.
			Take(client, 0, 0, 0);
			if (!stream || !packet || !data || !capacity)
				return;
			for (auto& slot : slots_)
			{
				const void* empty = nullptr;
				// Reserve with a private sentinel. Publish the client only
				// after all fields are initialized.
				if (slot.client.compare_exchange_strong(empty, &slot))
				{
					slot.stream = stream;
					slot.packet = packet;
					slot.data = data;
					slot.capacity = capacity;
					slot.client.store(client);
					return;
				}
			}
		}

		// Consume even discarded, oversized and mismatched releases.
		unsigned char* Take(const void* client, uint64_t stream, uint64_t packet, uint32_t written) noexcept
		{
			if (!client)
				return nullptr;
			for (auto& slot : slots_)
			{
				auto expected = client;
				if (slot.client.load() != client || !slot.client.compare_exchange_strong(expected, &slot))
					continue;
				auto* data = slot.stream == stream && slot.packet == packet && written && written <= slot.capacity
					? slot.data : nullptr;
				slot.client.store(nullptr);
				return data;
			}
			return nullptr;
		}
	};
}
