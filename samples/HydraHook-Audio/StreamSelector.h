#pragma once

#include "AudioDsp.h"

namespace audio
{
	struct StreamStats
	{
		uint64_t id{}, lastPacket{}, lastAudible{};
		uint32_t packets{}, silentPackets{};
		Meter meter{};
		bool audible{};
	};

	// Accessed by one producer at a time. Never retain the borrowed WASAPI buffer.
	struct StreamSelector
	{
		std::array<StreamStats, 16> streams{};
		uint64_t selected{};

		bool Observe(uint64_t id, uint64_t now, uint64_t manual, const Format& fmt,
			const unsigned char* data, uint32_t frames, bool silent) noexcept
		{
			StreamStats* slot = nullptr;
			StreamStats* current = nullptr;
			for (auto& stream : streams)
			{
				if (stream.id == selected)
					current = &stream;
				if (stream.id == id)
					slot = &stream;
				else if (!slot && (!stream.id || (now - stream.lastPacket >= 1000 && stream.id != manual)))
					slot = &stream;
			}
			// A paused pin may have lost its slot between the UI snapshot
			// and selection. Only the manual pin may evict an active meter.
			if (!slot && id && id == manual)
				slot = &*std::min_element(streams.begin(), streams.end(),
					[](const StreamStats& lhs, const StreamStats& rhs) { return lhs.lastPacket < rhs.lastPacket; });
			if (!slot)
				return false;
			if (slot->id != id)
				*slot = StreamStats{ id };
			slot->lastPacket = now;
			++slot->packets;
			auto& meter = slot->meter;
			meter = {};
			if (silent)
				++slot->silentPackets;
			else
			{
				for (uint32_t i = 0; i < frames; ++i, data += fmt.stride)
					for (uint32_t channel = 0; channel < fmt.channels; ++channel)
					{
						const float x = fmt.Decode(data + channel * (fmt.bits / 8));
						meter.peak = (std::max)(meter.peak, std::abs(x));
						meter.rms += x * x;
					}
				meter.rms = std::sqrt(meter.rms / (static_cast<float>(frames) * fmt.channels));
			}
			const bool signal = meter.peak > .0001f;
			if (signal)
			{
				slot->audible = true;
				slot->lastAudible = now;
			}
			// A silent keepalive cannot renew the audible stream's lease.
			if (manual)
			{
				if (manual != id)
					return false;
				selected = manual;
			}
			else if (!current || !selected || current->id != selected || now - current->lastPacket >= 1000 ||
				(signal && (!current->audible || now - current->lastAudible >= 500)))
				selected = id;
			return selected == id;
		}
	};
}
