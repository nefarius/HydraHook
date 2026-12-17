#include "AudioBufferTracker.h"
#include "StreamSelector.h"
#include "SpectrumAnalyzer.h"
#include <stdexcept>

namespace
{
	using namespace audio;

	void Require(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message);
	}

	void Selection()
	{
		StreamSelector selector;
		const Format fmt{Encoding::Float32, 48000, 2, 32, 32, 8, true};
		float data[]{0.f, 0.f};
		auto packet = [&](uint64_t id, uint64_t time, uint64_t manual = 0, bool silent = false) {
			return selector.Observe(id, time, manual, fmt, silent ? nullptr :
				reinterpret_cast<unsigned char*>(data), 1, silent);
		};
		Require(packet(1, 0), "initial zero stream");
		data[1] = .5f;
		Require(packet(2, 1), "audible second stream wins");
		Require(!packet(1, 100), "short pause retains stream");
		Require(packet(2, 490, 0, true), "silent flag ignores stale samples");
		Require(packet(1, 501), "silent keepalive must not renew lease");
		Require(!packet(1, 502, 2) && packet(2, 503, 2, true), "manual pin overrides activity");
		Require(packet(1, 1100), "auto resumes after manual selection");

		// The UI still shows 1 after its slot has been recycled.
		selector = {};
		packet(1, 0);
		for (uint64_t id = 2; id <= 17; ++id)
			packet(id, 1100 + id);
		Require(!packet(18, 1120), "Unpinned stream displaced an active meter");
		Require(packet(1, 1121, 1) && selector.selected == 1, "Full table rejected the returning pin");
		Require(!packet(2, 1122, 1) && packet(1, 1123, 1), "Returning pin lost its meter");
		Require(selector.streams[0].id == 1 && selector.streams[0].packets == 2,
			"Pin did not replace the oldest meter or lost its stats");
	}

	void PinnedPackets()
	{
		AudioRingBuffer<4> ring;
		PinnedDsp dsp;
		Settings gain{true, false, false, false, .25f};
		Format fmt{Encoding::Float32, 48000, 1, 32, 32, 4, true};
		StreamSource first{1, {48000, 1, 1, true}}, second{2, {44100, 1, 1, true}};
		float sample = 1.f;
		auto* data = reinterpret_cast<unsigned char*>(&sample);
		std::array<Stereo, 4> block{};
		dsp.Process(ring, false, first, fmt, data, 1, false, gain);
		Require(sample == .25f && !ring.Drain(block), "Meter contention bypassed gain or wrote to ring");
		Require(dsp.TryAcquire(0), "Cannot acquire idle DSP");
		dsp.Process(ring, false, first, fmt, data, 1, false, gain);
		Require(sample == .0625f && !ring.Drain(block), "Overlapping target lost gain");
		dsp.state.store(0);
		dsp.Process(ring, true, first, fmt, data, 1, false, {});
		fmt.rate = 44100;
		sample = .5f;
		dsp.Process(ring, true, second, fmt, data, 1, false, {});
		StreamSource source;
		Require(ring.Drain(block, &source) == 1 && source == first && block[0].left == .0625f,
			"Queued audio crossed a stream boundary");
		Require(ring.Drain(block, &source) == 1 && source == second && block[0].left == .5f,
			"Wrong format after handoff");

		const Settings night{true, false, false, true, 1.f};
		fmt.rate = 48000;
		sample = 1.f;
		dsp.Process(ring, false, first, fmt, data, 1, false, night);
		fmt.rate = 44100;
		sample = .1f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night);
		Require(std::abs(sample - .2f) < .0001f, "Night Mode retained the previous stream envelope");

		sample = 1.f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 1);
		fmt.rate = 48000;
		dsp.Process(ring, false, first, fmt, data, 1, false, {}, 2);
		fmt.rate = 44100;
		sample = .1f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 3);
		Require(std::abs(sample - .2f) < .0001f, "Reselecting a stream reused stale compression");

		sample = 1.f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 3);
		sample = .1f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 4);
		Require(std::abs(sample - .2f) < .0001f, "Generation alone must reset compression");

		// A paused after authorization. B has already established its envelope
		// without the telemetry guard when A resumes and publishes its packet.
		sample = 1.f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 4);
		fmt.rate = 48000;
		sample = .1f;
		Require(!dsp.TryAcquire(3), "Late packet could claim the successor compressor");
		Require(dsp.TryAcquire(4), "Late packet blocked the successor");
		dsp.state.store(4);
		dsp.Process(ring, true, first, fmt, data, 1, false, night, 3);
		Require(ring.Drain(block, &source) == 1 && source == first && std::abs(sample - .2f) < .0001f &&
			std::abs(block[0].left - .2f) < .0001f,
			"Late packet lost its own DSP or telemetry");
		fmt.rate = 44100;
		sample = .1f;
		dsp.Process(ring, false, second, fmt, data, 1, false, night, 4);
		Require(std::abs(sample - .0875f) < .0001f, "Late packet displaced the current compressor");

		PinnedDsp samePin;
		Parameters params;
		params.night = true;
		params.enabled = true;
		sample = 1.f;
		samePin.Process(ring, false, second, fmt, data, 1, false, params.Snapshot(), params.generation.load());
		params.Bypass();
		Require(!params.Snapshot().enabled, "Bypass left DSP active");
		params.enabled = true;
		sample = .1f;
		samePin.Process(ring, false, second, fmt, data, 1, false, params.Snapshot(), params.generation.load());
		Require(std::abs(sample - .2f) < .0001f, "Re-enabling DSP reused a pre-bypass peak");
	}

	void Tracker()
	{
		AudioBufferTracker tracker;
		unsigned char a{}, b{};
		tracker.Begin(&a, 1, 10, &a, 8);
		tracker.Begin(&b, 2, 11, &b, 4);
		Require(tracker.Take(&b, 2, 11, 5) == nullptr, "Oversized release accepted");
		Require(tracker.Take(&b, 2, 11, 1) == nullptr, "Invalid release retained pointer");
		Require(tracker.Take(&a, 1, 10, 4) == &a, "Partial release lost across clients");
		Require(tracker.Take(&a, 1, 10, 4) == nullptr, "Duplicate release accepted");
		tracker.Begin(&a, 1, 12, &a, 8);
		Require(tracker.Take(&a, 3, 12, 8) == nullptr, "Reused client matched stale stream");
		tracker.Begin(&a, 3, 13, &b, 4);
		tracker.Begin(&a, 4, 14, &a, 8);
		Require(tracker.Take(&a, 4, 14, 8) == &a, "New acquisition did not replace missing release");
		tracker.Begin(&a, 4, 15, &a, 8);
		Require(!tracker.Take(&a, 4, 15, 0) && !tracker.Take(&a, 4, 15, 1), "Discard retained pointer");
		tracker.Begin(&a, 4, 16, &a, 8);
		Require(!tracker.Take(&a, 4, 17, 8), "Skipped release and acquisition reused expired packet");
		tracker.Begin(&a, 4, 0, &a, 8);
		Require(!tracker.Take(&a, 4, 0, 8), "Untracked packet accepted");
	}

	void Ring()
	{
		AudioRingBuffer<4> ring;
		float index = 0;
		auto next = [&](uint32_t) { ++index; return Stereo{index, -index}; };
		ring.Produce(3, next);
		std::array<Stereo, 4> output;
		Require(ring.Drain(std::span(output).first(2)) == 2 && output[1].right == -2, "Partial drain");
		ring.Produce(5, next);
		Require(index == 8 && ring.Dropped() == 2, "Overflow stopped processing or miscounted drops");
		Require(ring.Drain(output) == 4 && !ring.Drain(output), "Ring full/empty distinction");
		for (size_t i = 0; i < output.size(); ++i)
			Require(output[i].left == static_cast<float>(i + 3), "Ring overwrote unread frames");
	}

	void Codecs()
	{
		for (const Format fmt : {
			Format{Encoding::Float32, 48000, 1, 32, 32, 4, true},
			Format{Encoding::Pcm8, 48000, 1, 8, 8, 1, true},
			Format{Encoding::Pcm16, 44100, 1, 16, 16, 2, true},
			Format{Encoding::Pcm24, 44100, 1, 24, 24, 3, true},
			Format{Encoding::Pcm32, 48000, 1, 32, 32, 4, true},
			Format{Encoding::Pcm32, 48000, 1, 32, 24, 4, true}})
		{
			Require(fmt.Supported(1), "Supported format rejected");
			unsigned char bytes[6]{};
			bytes[fmt.stride + 1] = 123;
			auto* sample = bytes + 1;
			for (float value : {-1.f, -.5f, 0.f, .5f, 1.f})
			{
				fmt.Encode(sample, value);
				Require(std::abs(fmt.Decode(sample) - value) <= 1.f / 128, "Unaligned codec round trip");
				Require(bytes[0] == 0 && bytes[fmt.stride + 1] == 123, "Codec wrote outside container");
				if (fmt.valid < fmt.bits)
					Require(!sample[0], "Valid bits not left aligned");
			}
			if (fmt.encoding != Encoding::Float32)
			{
				fmt.Encode(sample, -2.f);
				Require(fmt.Decode(sample) == -1.f, "Negative PCM saturation");
				fmt.Encode(sample, 2.f);
				Require(fmt.Decode(sample) > .99f, "Positive PCM saturation");
			}
		}
		const Format packed{Encoding::Pcm24, 48000, 1, 24, 24, 3, true};
		unsigned char minusHalf[]{0, 0, 0xc0};
		Require(packed.Decode(minusHalf) == -.5f, "PCM24 sign extension");
		const Format pcm8{Encoding::Pcm8, 48000, 1, 8, 8, 1, true};
		unsigned char midpoint = 128;
		Require(pcm8.Decode(&midpoint) == 0, "Offset-binary silence");
	}

	void Processing()
	{
		AudioDsp dsp;
		AudioRingBuffer<4> ring;
		const Format fmt{Encoding::Float32, 48000, 2, 32, 32, 8, true};
		float input[]{.5f, -.25f, 0.f, .25f};
		auto* bytes = reinterpret_cast<unsigned char*>(input);
		std::array<Stereo, 4> output;
		Parameters params;
		params.mute = true;
		dsp.Process(ring, fmt, bytes, 2, false, params.Snapshot());
		Require(input[0] == .5f && input[1] == -.25f && ring.Drain(output) == 2, "Default bypass");
		const auto meter = Meter::Measure(std::span(output).first(2), &Stereo::left);
		Require(meter.peak == .5f && std::abs(Db(meter.rms) + 9.031f) < .01f && Db(0) < -100, "Meter dBFS");

		params.enabled = true;
		dsp.Process(ring, fmt, nullptr, 2, true, params.Snapshot());
		Require(ring.Drain(output) == 2 && output[0].left == 0 && output[1].right == 0, "Silent packet");
		dsp.Process(ring, fmt, bytes, 2, true, params.Snapshot());
		Require(input[0] == .5f && ring.Drain(output) == 2, "Silent packet was modified");
		auto malformed = fmt;
		malformed.exact = false;
		dsp.Process(ring, malformed, bytes, 2, false, params.Snapshot());
		Require(input[0] == .5f && !ring.Drain(output), "Mix fallback accessed PCM");
		malformed = fmt;
		malformed.stride = 4;
		Require(!malformed.Supported(1), "Malformed block alignment");
		malformed = fmt;
		malformed.valid = 24;
		Require(!malformed.Supported(1), "Malformed float valid bits");

		dsp.Process(ring, fmt, bytes, 1, false, params.Snapshot());
		Require(!input[0] && !input[1] && input[3] == .25f, "Partial mute crossed packet boundary");
		params.mute = false;
		params.gain = 2.f;
		dsp.Process(ring, fmt, bytes, 2, false, params.Snapshot());
		Require(input[3] == .5f, "Linear gain");
		params.limiter = true;
		dsp.Process(ring, fmt, bytes, 2, false, params.Snapshot());
		Require(input[3] > .8f && input[3] < 1.f, "Limiter on ring overflow");
		params.limiter = false;
		params.night = true;
		params.gain = 1.f;
		input[0] = 1.f;
		input[1] = .5f;
		dsp.Process(ring, fmt, bytes, 1, false, params.Snapshot());
		Require(input[0] < 1.f && input[0] == 2 * input[1], "Linked compression");

		ring.Drain(output);
		const Format mono{Encoding::Pcm8, 48000, 1, 8, 8, 1, true};
		unsigned char data = 192;
		dsp.Process(ring, mono, &data, 1, false, {});
		Require(ring.Drain(output) == 1 && output[0].left == .5f && output[0].right == .5f, "Mono fold");
	}

	void Spectrum()
	{
		for (const size_t n : {512u, 1024u, 2048u})
		{
			std::array<Stereo, 2048> signal{};
			SpectrumAnalyzer analyzer;
			for (size_t i = 0; i < n; ++i)
			{
				const float x = std::sin(2.f * std::numbers::pi_v<float> * static_cast<float>(i) / 32);
				signal[i] = {x, -x};
			}
			auto samples = std::span(signal).first(n);
			analyzer.Analyze(samples, 48000, .2f);
			// 1500 Hz falls in band floor(16 * log10(1500 / 20)) = 30.
			Require(std::abs(analyzer.level[30] - 1.f) < .002f, "Stereo FFT normalization or band mapping");
			signal.fill({});
			analyzer.Analyze(samples, 48000, .1f);
			Require(analyzer.hold[30] < 1.f && analyzer.hold[30] > analyzer.level[30] &&
				analyzer.level[30] > 0.f, "Peak and level release");
		}
	}
}

void RunAudioDspTests()
{
	Selection();
	PinnedPackets();
	Tracker();
	Ring();
	Codecs();
	Processing();
	Spectrum();
}
