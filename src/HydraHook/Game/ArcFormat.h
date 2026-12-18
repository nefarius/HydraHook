#pragma once

#include <Windows.h>
#include <atomic>
#include "ArcBuild.h"
#include <optional>
#include "HydraHook/Engine/HydraHookCoreAudio.h"

bool ParseArcFormat(const WAVEFORMATEX* wave, HYDRAHOOK_ARC_FORMAT& format) noexcept;

struct ArcPostCallbackScope
{
	inline static thread_local const ArcPostCallbackScope* Current = nullptr;
	PHYDRAHOOK_EVT_POST_EXTENSION const Extension;
	const HRESULT Result;

	ArcPostCallbackScope(PHYDRAHOOK_EVT_POST_EXTENSION extension, HRESULT result) noexcept
		: Extension(extension), Result(result), previous(Current)
	{
		Current = this;
	}
	~ArcPostCallbackScope() { Current = previous; }
	ArcPostCallbackScope(const ArcPostCallbackScope&) = delete;
	ArcPostCallbackScope& operator=(const ArcPostCallbackScope&) = delete;

private:
	const ArcPostCallbackScope* previous;
};

namespace CoreAudioHooking
{
	// WASAPI requires GetBuffer and ReleaseBuffer on the same thread. Track
	// the actual calls even when the callback table cannot be acquired.
	struct Packet
	{
		IAudioRenderClient* client{};
		UINT64 id{};
	};
	inline thread_local Packet pending[32]{};
	inline thread_local Packet current{};

	inline Packet Consume(IAudioRenderClient* client) noexcept
	{
		for (auto& slot : pending)
			if (slot.client == client)
			{
				const auto packet = slot;
				slot = {};
				return packet;
			}
		return {};
	}

	inline Packet Acquire(IAudioRenderClient* client) noexcept
	{
		static std::atomic<UINT64> sequence{};
		Consume(client);
		for (auto& slot : pending)
			if (!slot.client)
				return slot = {client, ++sequence};
		return {}; // Never infer packet ownership on overflow.
	}

	struct PacketScope
	{
		Packet previous = current;
		explicit PacketScope(Packet packet) noexcept { current = packet; }
		~PacketScope() { current = previous; }
	};

	inline thread_local bool probing = false;
	struct ProbeScope
	{
		bool previous = probing;
		ProbeScope() noexcept { probing = true; }
		~ProbeScope() { probing = previous; }
		ProbeScope(const ProbeScope&) = delete;
		ProbeScope& operator=(const ProbeScope&) = delete;
	};

	AudioSesMatch IdentifyAudioSes(UINT_PTR get, UINT_PTR release,
	                              std::span<const AudioSesBuild> builds = VerifiedAudioSes) noexcept;
	std::optional<std::uint64_t> RequestCatalog(UINT_PTR get, UINT_PTR release) noexcept;
	void CatalogStartFailed(std::uint64_t request) noexcept;
	void ReadPendingCatalog() noexcept;
	bool RecoverLayout(AudioSesMatch match, IAudioRenderClient* render, GUID& identity, HYDRAHOOK_ARC_FORMAT& format) noexcept;
	void ResetFormats(HYDRAHOOK_ARC_FORMAT mix = {}, AudioSesMatch audioSes = {}) noexcept;
	void RecordInitialization(IUnknown* client, const WAVEFORMATEX* wave,
	                          AUDCLNT_SHAREMODE mode, DWORD flags) noexcept;
	void RecordService(IUnknown* client, IAudioRenderClient* render) noexcept;
	bool LookupFormat(IAudioRenderClient* render, HYDRAHOOK_ARC_FORMAT& format, BOOL* recovered = nullptr) noexcept;
}
