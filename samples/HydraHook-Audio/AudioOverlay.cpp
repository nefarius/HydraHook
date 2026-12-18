#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../HydraHook-ImGui/dllmain.h"
#include "../HydraHook-ImGui/KeyToggle.h"
#include <HydraHook/Engine/HydraHookCoreAudio.h>
#include "AudioBufferTracker.h"
#include "SpectrumAnalyzer.h"
#include "StreamSelector.h"
#include <cstdio>
#include <mutex>
#include <new>

using namespace audio;

static_assert(std::atomic<StreamBadge>::is_always_lock_free);

struct OverlaySceneContext
{
	AudioBufferTracker tracker;
	Parameters params;
	AudioRingBuffer<16384> ring;
	StreamSource rendered{};
	std::atomic<StreamBadge> fallback{};
	std::atomic<uint32_t> packets{};

	// Serialize telemetry and ring writes independently of pinned DSP.
	std::atomic_flag producing{};
	StreamSelector selector;
	std::atomic<uint64_t> manual{}, dspTarget{};
	std::atomic_flag publishing{};
	StreamSelector published, display;
	PinnedDsp dsp;

	// Render threads only.
	std::mutex ui;
	KeyToggle toggle;
	bool visible{true}, interactive{}, cursorDirty{}, curve{}, waveform{};
	int resolution{1};
	float gainDb{};
	// Only start/stop take this mutex. Cancellation never waits for a read.
	std::mutex captureMutex;
	static constexpr unsigned Owner = 1, Reader = 2;
	std::atomic<unsigned> holders{};
	HYDRAHOOK_PROCESS_AUDIO capture{};

	void ReleaseCaptureHolder(unsigned bit)
	{
		auto handle = capture;
		if (holders.fetch_and(~bit) == bit)
			HydraHookProcessAudioStop(handle);
	}

	HRESULT captureStatus = S_FALSE;
	UINT32 mixDropped{};
	bool forceMix{}, usingMix{};
	uint64_t lastDrain{}, lastMix{}, lastSignal{};
	std::array<Stereo, 2048> direct{}, mix{};
	std::array<Stereo, 2048> history{};
	std::array<float, 2048> trace{};
	SpectrumAnalyzer spectrum;
};

namespace
{
	Encoding Identify(HYDRAHOOK_ARC_SAMPLE_FORMAT type) noexcept
	{
		switch (type)
		{
		case HydraHookArcFloat32: return Encoding::Float32;
		case HydraHookArcPcm8: return Encoding::Pcm8;
		case HydraHookArcPcm16: return Encoding::Pcm16;
		case HydraHookArcPcm24: return Encoding::Pcm24;
		case HydraHookArcPcm32: return Encoding::Pcm32;
		default: return Encoding::Unknown;
		}
	}

	StreamBadge Badge(const HYDRAHOOK_ARC_FORMAT& f) noexcept
	{
		return { f.SampleRate, static_cast<uint16_t>(f.Channels),
			static_cast<uint8_t>(Identify(f.SampleFormat)), f.IsExact != FALSE };
	}

	void PostGet(IAudioRenderClient* client, UINT32 frames, BYTE** out,
		PHYDRAHOOK_EVT_POST_EXTENSION extension) noexcept
	{
		HRESULT result{};
		if (!extension || !extension->Context || !HydraHookEngineGetARCCallResult(extension, &result)
			|| result != S_OK || !frames)
			return;
		auto* scene = OverlaySceneFromContext(extension->Context);
		if (!scene)
			return;
		HYDRAHOOK_ARC_FORMAT f;
		HYDRAHOOK_ARC_FORMAT_INIT(&f);
		BOOL recovered{};
		const bool known = HydraHookEngineGetARCFormatWithRecovery(client, &f, &recovered) != FALSE;
		if (known && !f.IsExact)
			scene->fallback.store(Badge(f));
		const bool exact = known && f.IsExact && f.StreamId && f.PacketId;
		scene->tracker.Begin(client, exact ? f.StreamId : 0, f.PacketId, exact && out ? *out : nullptr, frames);
	}

	void PreRelease(IAudioRenderClient* client, UINT32 frames, DWORD flags,
		PHYDRAHOOK_EVT_PRE_EXTENSION extension) noexcept
	{
		if (!extension || !extension->Context)
			return;
		auto* scene = OverlaySceneFromContext(extension->Context);
		if (!scene)
			return;
		HYDRAHOOK_ARC_FORMAT f;
		HYDRAHOOK_ARC_FORMAT_INIT(&f);
		BOOL recovered{};
		const bool exact = HydraHookEngineGetARCFormatWithRecovery(client, &f, &recovered) && f.IsExact && f.StreamId && f.PacketId;
		auto* data = scene->tracker.Take(client, exact ? f.StreamId : 0, f.PacketId, frames);
		if (!exact || !data || (flags & ~static_cast<DWORD>(AUDCLNT_BUFFERFLAGS_SILENT)))
			return;

		const Format fmt{ Identify(f.SampleFormat), f.SampleRate, f.Channels, f.BitsPerSample,
			f.ValidBitsPerSample, f.BlockAlign, true };
		if (!fmt.Supported(frames))
			return;
		const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
		// Bracket authorization with the selection generation. A rapid
		// A -> B -> A switch can restore both IDs while changing the pin.
		const auto generation = scene->params.generation.load();
		// Read the pin after claiming telemetry so a delayed producer cannot
		// publish an older selection after its successor has published.
		const bool meter = !scene->producing.test_and_set(std::memory_order_acquire);
		const auto manual = scene->manual.load();
		const bool selected = meter &&
			scene->selector.Observe(f.StreamId, GetTickCount64(), manual, fmt, data, frames, silent);
		auto settings = scene->params.Snapshot();
		settings.enabled = settings.enabled && manual == f.StreamId && scene->dspTarget.load() == f.StreamId &&
			generation == scene->params.generation.load();
		if (selected || settings.enabled)
			scene->dsp.Process(scene->ring, selected, {f.StreamId, Badge(f), recovered != FALSE}, fmt, data, frames, silent, settings, generation);
		if (!meter)
			return;
		if (selected)
			scene->packets.fetch_add(1, std::memory_order_relaxed);
		if (!scene->publishing.test_and_set(std::memory_order_acquire))
		{
			scene->published = scene->selector;
			scene->publishing.clear(std::memory_order_release);
		}
		scene->producing.clear(std::memory_order_release);
	}

	void Drain(OverlaySceneContext& scene)
	{
		bool directChanged = false;
		std::array<Stereo, 2048> block;
		const auto now = GetTickCount64();
		for (int pass = 0; pass < 8; ++pass)
		{
			StreamSource source;
			const auto count = scene.ring.Drain(block, &source);
			if (!count)
				break;
			scene.lastDrain = now;
			auto& history = scene.direct;
			if (scene.rendered != source)
			{
				scene.rendered = source;
				directChanged = true;
				history.fill({});
				scene.lastSignal = 0;
			}
			std::move(history.begin() + count, history.end(), history.begin());
			std::copy_n(block.begin(), count, history.end() - count);
		}
		if (now - scene.lastDrain > 100)
			scene.direct.fill({});
		if (std::ranges::any_of(scene.direct, [](Stereo frame) {
			return std::abs(frame.left) > .0001f || std::abs(frame.right) > .0001f;
		}))
			scene.lastSignal = now;

		std::array<HYDRAHOOK_AUDIO_FRAME, 2048> frames;
		for (int pass = 0; pass < 8; ++pass)
		{
			UINT32 count{};
			unsigned expected = OverlaySceneContext::Owner;
			if (!scene.holders.compare_exchange_strong(expected, OverlaySceneContext::Owner | OverlaySceneContext::Reader))
				break;
			scene.captureStatus = HydraHookProcessAudioRead(scene.capture, frames.data(),
				static_cast<UINT32>(frames.size()), &count, &scene.mixDropped);
			scene.ReleaseCaptureHolder(OverlaySceneContext::Reader);
			if (!count)
				break;
			scene.lastMix = now;
			std::move(scene.mix.begin() + count, scene.mix.end(), scene.mix.begin());
			std::transform(frames.begin(), frames.begin() + count, scene.mix.end() - count,
				[](HYDRAHOOK_AUDIO_FRAME frame) { return Stereo{frame.Left / 32768.f, frame.Right / 32768.f}; });
		}
		if (now - scene.lastMix > 100)
			scene.mix.fill({});
		const bool wasMix = scene.usingMix;
		scene.usingMix = scene.forceMix || (!scene.manual.load() && scene.lastMix &&
			now - scene.lastMix < 1000 && (!scene.lastSignal || now - scene.lastSignal >= 500));
		if (wasMix != scene.usingMix || (!scene.usingMix && directChanged))
		{
			scene.spectrum.level.fill(0);
			scene.spectrum.hold.fill(0);
		}
		scene.history = scene.usingMix ? scene.mix : scene.direct;
	}

	float Height(float amplitude)
	{
		return std::clamp((Db(amplitude) + 80.f) / 80.f, 0.f, 1.f);
	}

	void Spectrum(OverlaySceneContext& scene, uint32_t rate)
	{
		auto& fft = scene.spectrum;
		const auto samples = std::span(scene.history).last(512u << scene.resolution);
		fft.Analyze(samples, rate, ImGui::GetIO().DeltaTime);
		const auto pos = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		const float step = width / SpectrumAnalyzer::Bands;
		const float bottom = pos.y + 120;
		auto* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, {pos.x + width, bottom}, IM_COL32(9, 15, 24, 215));
		ImVec2 previous{};
		for (size_t i = 0; i < SpectrumAnalyzer::Bands; ++i)
		{
			const float x = pos.x + static_cast<float>(i) * step;
			const float y = bottom - Height(fft.level[i]) * 120;
			const float peak = bottom - Height(fft.hold[i]) * 120;
			const ImVec2 point{x + step * .5f, y};
			constexpr auto color = IM_COL32(48, 216, 185, 255);
			if (!scene.curve)
				draw->AddRectFilled({x + 1, y}, {x + step - 1, bottom}, color);
			else if (i)
				draw->AddLine(previous, point, color, 2.f);
			previous = point;
			draw->AddLine({x + 1, peak}, {x + step - 1, peak}, IM_COL32(255, 194, 86, 255));
		}
		ImGui::Dummy({width, 120});
		ImGui::TextDisabled("20 Hz");
		ImGui::SameLine(width / 3);
		ImGui::TextDisabled("200");
		ImGui::SameLine(2 * width / 3);
		ImGui::TextDisabled("2k");
		ImGui::SameLine(width - 30);
		ImGui::TextDisabled("20k");
		if (scene.waveform)
		{
			for (size_t i = 0; i < samples.size(); ++i)
				scene.trace[i] = samples[i].left;
			ImGui::PlotLines("##scope", scene.trace.data(), static_cast<int>(samples.size()),
				0, "L", -1, 1, {width, 64});
		}
	}

	void MeterRow(const char* channel, Meter meter)
	{
		ImGui::Text("%s   RMS %6.1f   Peak %6.1f dBFS", channel, Db(meter.rms), Db(meter.peak));
		if (meter.peak >= 1.f)
		{
			ImGui::SameLine();
			ImGui::TextColored({1, .32f, .23f, 1}, "CLIP");
		}
		ImGui::ProgressBar(Height(meter.rms), {-1, 5}, "");
	}

	void Check(const char* label, std::atomic<bool>& flag)
	{
		bool value = flag.load();
		if (ImGui::Checkbox(label, &value))
			flag.store(value);
	}

	void Controls(OverlaySceneContext& scene)
	{
		if (!scene.publishing.test_and_set(std::memory_order_acquire))
		{
			scene.display = scene.published;
			scene.publishing.clear(std::memory_order_release);
		}
		const auto now = GetTickCount64();
		const auto manual = scene.manual.load();
		auto select = [&](uint64_t id, bool mix = false) {
			scene.forceMix = mix;
			scene.dspTarget.store(0);
			scene.manual.store(id);
			scene.params.Bypass();
		};
		char label[96];
		std::snprintf(label, sizeof(label), "%s #%llu", manual ? "Manual" : "Auto", manual ? manual : scene.display.selected);
		const char* source = label;
		if (scene.forceMix)
			source = "Game mix";
		else if (!manual && scene.usingMix)
			source = "Auto (game mix)";
		else if (!manual && !scene.display.selected)
			source = "Auto (waiting)";
		if (ImGui::BeginCombo("Stream", source))
		{
			if (ImGui::Selectable("Auto (follow signal)", !manual && !scene.forceMix))
				select(0);
			if (ImGui::Selectable("Game mix (read only)", scene.forceMix))
				select(0, true);
			for (const auto& stream : scene.display.streams)
			{
				if (!stream.id || now - stream.lastPacket >= 1000)
					continue;
				std::snprintf(label, sizeof(label), "#%llu RMS %.1f Peak %.1f dBFS###%llu",
					stream.id, Db(stream.meter.rms), Db(stream.meter.peak), stream.id);
				if (ImGui::Selectable(label, manual == stream.id))
					select(stream.id);
				ImGui::TextDisabled("%u packets, %u flagged silent", stream.packets, stream.silentPackets);
			}
			ImGui::EndCombo();
		}
		if (FAILED(scene.captureStatus))
			ImGui::TextDisabled("Game mix unavailable (0x%08lX)", static_cast<unsigned long>(scene.captureStatus));
		else
			ImGui::TextDisabled("Game mix frames dropped: %u", scene.mixDropped);
		ImGui::SetNextItemWidth(100);
		ImGui::Combo("FFT", &scene.resolution, "512\0" "1024\0" "2048\0");
		ImGui::SameLine();
		ImGui::Checkbox("Curve", &scene.curve);
		ImGui::SameLine();
		ImGui::Checkbox("Waveform", &scene.waveform);
		if (ImGui::CollapsingHeader("In-place DSP"))
		{
			if (!scene.manual.load())
				ImGui::TextDisabled("Select a stream to enable DSP");
			ImGui::BeginDisabled(!scene.manual.load());
			bool enabled = scene.params.enabled.load();
			if (ImGui::Checkbox("Enable", &enabled))
			{
				scene.dspTarget.store(enabled ? scene.manual.load() : 0);
				if (enabled)
					scene.params.enabled.store(true);
				else
					scene.params.Bypass();
			}
			ImGui::SameLine();
			Check("Mute", scene.params.mute);
			if (ImGui::SliderFloat("Gain", &scene.gainDb, -36, 12, "%.1f dB", ImGuiSliderFlags_AlwaysClamp))
				scene.params.gain.store(std::pow(10.f, scene.gainDb / 20));
			Check("Limiter", scene.params.limiter);
			ImGui::SameLine();
			Check("Night Mode", scene.params.night);
			ImGui::EndDisabled();
		}
		ImGui::TextDisabled("Direct: %u packets, %u frames dropped", scene.packets.load(), scene.ring.Dropped());
	}
}

size_t OverlaySceneContextSize() { return sizeof(OverlaySceneContext); }
void OverlaySceneConstruct(OverlaySceneContext* scene) { new (scene) OverlaySceneContext(); }
void OverlaySceneDestroy(OverlaySceneContext* scene)
{
	OnOverlayStopRequested(scene);
	scene->~OverlaySceneContext();
}

void OnOverlayConfigureEngine(HYDRAHOOK_ENGINE_CONFIG& cfg)
{
	cfg.CoreAudio.HookCoreAudio = TRUE;
}

void OnOverlayEngineHooked(OverlaySceneContext* scene, PHYDRAHOOK_ENGINE engine)
{
	{
		std::lock_guard lock(scene->captureMutex);
		if (!scene->holders.load())
		{
			scene->lastMix = 0;
			scene->mix.fill({});
			scene->mixDropped = 0;
			scene->captureStatus = HydraHookProcessAudioStart(&scene->capture);
			if (SUCCEEDED(scene->captureStatus))
				scene->holders.store(OverlaySceneContext::Owner);
		}
	}
	HYDRAHOOK_ARC_EVENT_CALLBACKS callbacks;
	HYDRAHOOK_ARC_EVENT_CALLBACKS_INIT(&callbacks);
	callbacks.EvtHydraHookARCPostGetBuffer = PostGet;
	callbacks.EvtHydraHookARCPreReleaseBuffer = PreRelease;
	HydraHookEngineSetARCEventCallbacks(engine, &callbacks);
}

OverlayFrameState UpdateOverlayState(OverlaySceneContext* scene, bool closeRequested)
{
	std::lock_guard lock(scene->ui);
	const bool pressed = scene->toggle.Poll(VK_F12);
	if (closeRequested)
	{
		scene->interactive = false;
		scene->cursorDirty = true;
	}
	else if (pressed)
	{
		const auto modifiers = KeyToggle::CurrentModifiers();
		if (modifiers == kKeyModShift)
		{
			scene->interactive = !scene->interactive;
			scene->visible = true;
		}
		else if (!modifiers)
		{
			scene->visible = !scene->visible;
			scene->interactive = false;
		}
		scene->cursorDirty = true;
	}
	if (!scene->visible)
		Drain(*scene);
	return {scene->visible || scene->cursorDirty, scene->interactive, scene->interactive};
}

void OnOverlayContextCreated(OverlaySceneContext*, ImGuiIO& io)
{
	io.IniFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
}

void OnOverlayShutdown(OverlaySceneContext*) {}

void OnOverlayStopRequested(OverlaySceneContext* scene)
{
	std::lock_guard lock(scene->captureMutex);
	if (scene->holders.load() & OverlaySceneContext::Owner)
	{
		HydraHookProcessAudioRequestStop(scene->capture);
		scene->ReleaseCaptureHolder(OverlaySceneContext::Owner);
	}
}

void RenderScene(OverlaySceneContext* scene)
{
	std::lock_guard lock(scene->ui);
	ImGui::GetIO().MouseDrawCursor = scene->interactive;
	scene->cursorDirty = false;
	if (!scene->visible)
	{
		ImGui::Render();
		return;
	}
	Drain(*scene);
	ImGui::SetNextWindowPos({16, 16}, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize({400, 0});
	ImGui::SetNextWindowBgAlpha(.9f);
	const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
		ImGuiWindowFlags_NoSavedSettings | (scene->interactive ? 0 : ImGuiWindowFlags_NoInputs);
	if (ImGui::Begin("HydraHook Audio", nullptr, flags))
	{
		auto badge = scene->rendered.badge;
		if (!badge.rate || GetTickCount64() - scene->lastDrain >= 1000)
			badge = scene->fallback.load();
		constexpr const char* names[]{"Unknown", "Float32", "PCM8", "PCM16", "PCM24", "PCM32"};
		if (scene->usingMix)
		{
			if (FAILED(scene->captureStatus))
				ImGui::TextUnformatted("Game mix unavailable");
			else if (!scene->lastMix || GetTickCount64() - scene->lastMix >= 1000)
				ImGui::TextUnformatted("Waiting for game mix");
			else
				ImGui::TextUnformatted("48000 Hz  2 ch  PCM16  |  Game mix");
		}
		else if (badge.rate)
			ImGui::Text("%u Hz  %u ch  %s  |  %s", badge.rate, static_cast<unsigned>(badge.channels),
				names[badge.encoding], badge.exact ? "Exact" : "Mix fallback (no PCM)");
		else
			ImGui::TextDisabled("Waiting for a supported WASAPI stream");
		if (!scene->usingMix && badge.exact)
			ImGui::TextDisabled("Metering #%llu%s", scene->rendered.id, scene->rendered.recovered ? " (recovered)" : "");
		const auto target = scene->manual.load();
		if (target && (scene->usingMix || !badge.exact || target != scene->rendered.id))
			ImGui::TextDisabled("Waiting for stream #%llu", target);
		Spectrum(*scene, scene->usingMix || !badge.rate ? 48000 : badge.rate);
		MeterRow("L", Meter::Measure(scene->history, &Stereo::left));
		MeterRow("R", Meter::Measure(scene->history, &Stereo::right));
		ImGui::TextDisabled("F12 HUD  |  Shift+F12 controls  |  DSP %s",
			scene->params.enabled.load() ? "ON" : "bypassed");
		if (scene->interactive)
			Controls(*scene);
	}
	ImGui::End();
	ImGui::Render();
}
