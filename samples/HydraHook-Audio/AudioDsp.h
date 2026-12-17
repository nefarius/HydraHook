#pragma once

#include "AudioRingBuffer.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace audio
{
	enum class Encoding { Unknown, Float32, Pcm8, Pcm16, Pcm24, Pcm32 };

	struct Format
	{
		Encoding encoding{};
		uint32_t rate{}, channels{}, bits{}, valid{}, stride{};
		bool exact{};

		bool Supported(uint32_t frames) const noexcept
		{
			if (!exact || !rate || !channels || channels > 32 || !valid || valid > bits ||
				!stride || stride != channels * (bits / 8) ||
				frames > (std::numeric_limits<size_t>::max)() / stride)
				return false;
			switch (encoding)
			{
			case Encoding::Float32: return bits == 32 && valid == 32;
			case Encoding::Pcm8: return bits == 8;
			case Encoding::Pcm16: return bits == 16;
			case Encoding::Pcm24: return bits == 24;
			case Encoding::Pcm32: return bits == 32;
			default: return false;
			}
		}

		// Little-endian WASAPI samples need not be naturally aligned. Valid
		// bits are left-aligned; 8-bit PCM alone uses offset binary.
		float Decode(const unsigned char* p) const noexcept
		{
			if (encoding == Encoding::Float32)
			{
				float sample;
				std::memcpy(&sample, p, sizeof(sample));
				return std::isfinite(sample) ? std::clamp(sample, -16.f, 16.f) : 0.f;
			}
			uint32_t word = 0;
			std::memcpy(&word, p, bits / 8);
			if (bits == 8)
				word ^= 128;
			word <<= 32 - bits;
			word &= ~uint32_t{} << (32 - valid);
			return static_cast<float>(std::bit_cast<int32_t>(word)) / 2147483648.f;
		}

		void Encode(unsigned char* p, float sample) const noexcept
		{
			if (encoding == Encoding::Float32)
			{
				std::memcpy(p, &sample, sizeof(sample));
				return;
			}
			const double scale = static_cast<double>(uint32_t{1} << (valid - 1));
			const auto value = static_cast<int32_t>(std::clamp(std::round(sample * scale), -scale, scale - 1));
			uint32_t word = static_cast<uint32_t>(value) << (bits - valid);
			if (bits == 8)
				word ^= 128;
			std::memcpy(p, &word, bits / 8);
		}
	};

	struct Settings
	{
		bool enabled{}, mute{}, limiter{}, night{};
		float gain{1.f};
	};

	struct Parameters
	{
		std::atomic<bool> enabled{}, mute{}, limiter{}, night{};
		std::atomic<float> gain{1.f};
		std::atomic<uint64_t> generation{};

		// The UI is the sole writer. Invalidate the previous envelope even
		// when no audio packet arrives between bypass and re-enable.
		void Bypass() noexcept
		{
			enabled.store(false);
			++generation;
		}

		Settings Snapshot() const noexcept
		{
			return { enabled.load(), mute.load(), limiter.load(), night.load(), gain.load() };
		}
	};

	struct AudioDsp
	{
		float envelope{};

		template<uint32_t Capacity>
		void Process(AudioRingBuffer<Capacity>& ring, const Format& fmt, unsigned char* data,
			uint32_t frames, bool silent, Settings fx, StreamSource stream = {}, bool visualize = true) noexcept
		{
			if (!fmt.Supported(frames) || (!silent && !data))
				return;
			if (!std::isfinite(fx.gain) || fx.gain < 0.f || fx.gain > 4.f)
				fx.gain = 1.f;
			const float release = 1.f - 1.f / (std::max)(1.f, 0.12f * fmt.rate);
			auto process = [&](uint32_t i) -> Stereo
			{
				if (silent)
				{
					envelope *= release;
					return {};
				}
				auto* frame = data + static_cast<size_t>(i) * fmt.stride;
				const auto width = fmt.bits / 8;
				float samples[32];
				float peak = 0;
				for (uint32_t ch = 0; ch < fmt.channels; ++ch)
				{
					const float x = fmt.Decode(frame + ch * width);
					samples[ch] = fx.enabled ? (fx.mute ? 0.f : x * fx.gain) : x;
					peak = (std::max)(peak, std::abs(samples[ch]));
				}
				// Linked peak compressor: instant attack, ~120 ms decay,
				// 4:1 above -12 dBFS, +6 dB makeup.
				envelope = (std::max)(peak, envelope * release);
				float makeup = 1.f;
				if (fx.night)
					makeup = envelope > .25f ? 2.f * (.25f + (envelope - .25f) * .25f) / envelope : 2.f;

				Stereo mix;
				for (uint32_t ch = 0; ch < fmt.channels; ++ch)
				{
					float x = samples[ch];
					if (fx.enabled)
					{
						x *= makeup;
						const float over = std::abs(x) - .8f;
						if (fx.limiter && over > 0)
							x = std::copysign(.8f + .2f * over / (.2f + over), x);
						fmt.Encode(frame + ch * width, x);
						x = fmt.Decode(frame + ch * width);
					}
					// Fold channel pairs equally; a trailing odd channel
					// (including mono) contributes to both sides.
					if (!(ch & 1))
						mix.left += x;
					if ((ch & 1) || ch + 1 == fmt.channels)
						mix.right += x;
				}
				const float pairs = static_cast<float>((fmt.channels + 1) / 2);
				return { mix.left / pairs, mix.right / pairs };
			};
			if (visualize)
				ring.Produce(frames, process, stream);
			else
				for (uint32_t i = 0; i < frames; ++i)
					process(i);
		}
	};

	// Only the telemetry owner may publish samples. A busy meter never
	// prevents the pinned stream from processing its own host buffer.
	struct PinnedDsp
	{
		// Publish generation and ownership together. A delayed packet cannot
		// claim an idle compressor after a newer pin has established its state.
		static constexpr uint64_t Busy = uint64_t{1} << 63;
		std::atomic<uint64_t> state{};
		StreamSource owner{};
		uint64_t ownerGeneration{};
		AudioDsp pinned;

		bool TryAcquire(uint64_t generation) noexcept
		{
			auto observed = state.load(std::memory_order_relaxed);
			return observed <= generation && generation < Busy &&
				state.compare_exchange_strong(observed, generation | Busy, std::memory_order_acquire);
		}

		template<uint32_t Capacity>
		void Process(AudioRingBuffer<Capacity>& ring, bool visualize, StreamSource source,
			const Format& fmt, unsigned char* data, uint32_t frames, bool silent, Settings fx, uint64_t generation = 0) noexcept
		{
			// A target change may overlap the previous callback. Use packet-local
			// state in that case so neither callback waits or shares an envelope.
			if (!fx.enabled || !TryAcquire(generation))
			{
				AudioDsp{}.Process(ring, fmt, data, frames, silent, fx, source, visualize);
				return;
			}
			if (owner != source || ownerGeneration != generation)
			{
				ownerGeneration = generation;
				owner = source;
				pinned = {};
			}
			pinned.Process(ring, fmt, data, frames, silent, fx, source, visualize);
			state.store(generation, std::memory_order_release);
		}
	};

	inline float Db(float x) noexcept
	{
		return 20.f * std::log10((std::max)(x, .000001f));
	}

	struct Meter
	{
		float peak{}, rms{};

		static Meter Measure(std::span<const Stereo> frames, float Stereo::*channel) noexcept
		{
			Meter meter;
			for (const auto& frame : frames)
			{
				const float x = frame.*channel;
				meter.peak = (std::max)(meter.peak, std::abs(x));
				meter.rms += x * x;
			}
			if (!frames.empty())
				meter.rms = std::sqrt(meter.rms / static_cast<float>(frames.size()));
			return meter;
		}
	};
}
