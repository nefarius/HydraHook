#pragma once

#include <Windows.h>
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
	inline thread_local bool probing = false;
	struct ProbeScope
	{
		bool previous = probing;
		ProbeScope() noexcept { probing = true; }
		~ProbeScope() { probing = previous; }
		ProbeScope(const ProbeScope&) = delete;
		ProbeScope& operator=(const ProbeScope&) = delete;
	};

	void ResetFormats(HYDRAHOOK_ARC_FORMAT mix = {}) noexcept;
	void RecordInitialization(IUnknown* client, const WAVEFORMATEX* wave,
	                          AUDCLNT_SHAREMODE mode, DWORD flags) noexcept;
	void RecordService(IUnknown* client, IAudioRenderClient* render) noexcept;
	bool LookupFormat(IAudioRenderClient* render, HYDRAHOOK_ARC_FORMAT& format) noexcept;
}
