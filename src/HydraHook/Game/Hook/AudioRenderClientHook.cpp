/*
MIT License

Copyright (c) 2018-2026 Benjamin Höglinger-Stelzer

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/


#include "AudioRenderClientHook.h"
#include "Game/AudioSesCatalog.h"
#include "Game/CompatibilityCatalog.h"
#include "Exceptions.hpp"

#include <Utils/SrwLock.h>
#include <array>
#include <memory>
#include <type_traits>

using namespace HydraHook::Core::Exceptions;
using Microsoft::WRL::ComPtr;

CoreAudioHooking::AudioRenderClientHook::AudioRenderClientHook()
{
	if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
		throw ARCException("CoInitializeEx failed", apartment.result);

	ComPtr<IMMDeviceEnumerator> enumeratorPtr;
	HRESULT hr = CoCreateInstance(
		__uuidof(MMDeviceEnumerator),
		nullptr,
		CLSCTX_ALL,
		__uuidof(IMMDeviceEnumerator),
		reinterpret_cast<void**>(enumeratorPtr.GetAddressOf())
	);
	if (FAILED(hr))
	{
		throw ARCException("CoCreateInstance failed", hr);
	}

	ComPtr<IMMDevice> devicePtr;
	hr = enumeratorPtr->GetDefaultAudioEndpoint(eRender, eConsole, devicePtr.GetAddressOf());
	if (FAILED(hr))
	{
		throw ARCException("Failed to get default audio endpoint", hr);
	}

	hr = devicePtr->Activate(
		__uuidof(IAudioClient),
		CLSCTX_ALL,
		nullptr,
		reinterpret_cast<void**>(client.GetAddressOf())
	);
	if (FAILED(hr))
	{
		throw ARCException("Failed to activate IAudioClient instance", hr);
	}

	WAVEFORMATEX* pwfx = nullptr;
	hr = client->GetMixFormat(&pwfx);
	const std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(pwfx, CoTaskMemFree);
	if (FAILED(hr) || !pwfx)
	{
		throw ARCException("Failed to query the mix format", FAILED(hr) ? hr : E_POINTER);
	}

	ParseArcFormat(pwfx, mix);
	auto initializeAt = [&](DWORD sampleRate) -> HRESULT
	{
		pwfx->nSamplesPerSec = sampleRate;
		pwfx->nAvgBytesPerSec = sampleRate * pwfx->nBlockAlign;
		return client->Initialize(
			AUDCLNT_SHAREMODE_SHARED,
			0,
			10 * 1000 * 1000,
			0,
			pwfx,
			nullptr
		);
	};

	hr = initializeAt(pwfx->nSamplesPerSec);
	if (hr != S_OK)
	{
		hr = initializeAt(48000);
		if (hr != S_OK)
			hr = initializeAt(44100);
	}
	if (FAILED(hr))
	{
		throw ARCException("Failed to initialize IAudioClient instance", hr);
	}

	hr = client->GetService(
		__uuidof(IAudioRenderClient),
		reinterpret_cast<void**>(render.GetAddressOf())
	);
	if (FAILED(hr))
	{
		throw ARCException("Failed to request IAudioRenderClient service", hr);
	}

	const auto audio = *reinterpret_cast<size_t**>(client.Get());
	initialize = audio[3];
	getService = audio[14];
	const auto arc = *reinterpret_cast<size_t**>(render.Get());
	getBuffer = arc[3];
	releaseBuffer = arc[4];
}

size_t CoreAudioHooking::AudioRenderClientHook::sharedInitializeTarget() const
{
	ComPtr<IAudioClient3> client3;
	const auto hr = client.As(&client3);
	if (hr == E_NOINTERFACE)
		return 0;
	if (FAILED(hr))
		throw ARCException("Failed to query IAudioClient3", hr);
	return (*reinterpret_cast<size_t**>(client3.Get()))[20];
}

bool ParseArcFormat(const WAVEFORMATEX* wave, HYDRAHOOK_ARC_FORMAT& format) noexcept
{
	format = {};
	format.Size = sizeof(format);
	if (!wave || !wave->nChannels || !wave->nSamplesPerSec || !wave->wBitsPerSample ||
	    wave->wBitsPerSample % 8 || wave->nBlockAlign != wave->nChannels * (wave->wBitsPerSample / 8))
		return false;

	WORD tag = wave->wFormatTag;
	WORD valid = wave->wBitsPerSample;
	DWORD mask = 0;
	if (tag == WAVE_FORMAT_EXTENSIBLE)
	{
		if (wave->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
			return false;
		const auto ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wave);
		// KSDATAFORMAT_SUBTYPE_* use the standard wave tag GUID namespace.
		constexpr GUID pcm{WAVE_FORMAT_PCM, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
		constexpr GUID ieee{WAVE_FORMAT_IEEE_FLOAT, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
		if (ext->SubFormat == pcm)
			tag = WAVE_FORMAT_PCM;
		else if (ext->SubFormat == ieee)
			tag = WAVE_FORMAT_IEEE_FLOAT;
		else
			return false;
		valid = ext->Samples.wValidBitsPerSample;
		if (!valid || valid > wave->wBitsPerSample)
			return false;
		mask = ext->dwChannelMask;
	}
	if (tag == WAVE_FORMAT_IEEE_FLOAT && wave->wBitsPerSample == 32 && valid == 32)
		format.SampleFormat = HydraHookArcFloat32;
	else if (tag == WAVE_FORMAT_PCM)
	{
		switch (wave->wBitsPerSample)
		{
		case 8: format.SampleFormat = HydraHookArcPcm8; break;
		case 16: format.SampleFormat = HydraHookArcPcm16; break;
		case 24: format.SampleFormat = HydraHookArcPcm24; break;
		case 32: format.SampleFormat = HydraHookArcPcm32; break;
		default: return false;
		}
	}
	else
		return false;

	format.SampleRate = wave->nSamplesPerSec;
	format.Channels = wave->nChannels;
	format.BitsPerSample = wave->wBitsPerSample;
	format.ValidBitsPerSample = valid;
	format.BlockAlign = wave->nBlockAlign;
	format.ChannelMask = mask;
	return true;
}

namespace
{
	// Never retain COM references. Eviction costs precision, not correctness:
	// every successful initialization and render service replaces its old key,
	// even when the new format is unknown.
	template<class Client, class Value = HYDRAHOOK_ARC_FORMAT>
	struct FormatMap
	{
		struct Entry
		{
			Client* key{};
			Value value{};
		};
		std::array<Entry, 128> entries{};
		size_t next{};

		Value* find(Client* key) noexcept
		{
			for (auto& entry : entries)
				if (entry.key == key)
					return &entry.value;
			return nullptr;
		}

		void set(Client* key, const Value& value) noexcept
		{
			if (auto* existing = find(key))
				*existing = value;
			else
				entries[next++ % entries.size()] = {key, value};
		}
	};

	using ModuleRef = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;
	ModuleRef pendingImage(nullptr, FreeLibrary);
	SRWLOCK formatLock = SRWLOCK_INIT;
	FormatMap<IUnknown> clients;
	FormatMap<IAudioRenderClient> services;
	HYDRAHOOK_ARC_FORMAT defaultMix{};
	CoreAudioHooking::AudioSesMatch recovery{};
	hydrahook::catalog::ReadQueue<CoreAudioHooking::AudioSesBuild> audioCatalog;
	UINT_PTR catalogGet{}, catalogRelease{};
	std::atomic<UINT64> generation{};

	struct RecoveredStream
	{
		GUID identity;
		HYDRAHOOK_ARC_FORMAT layout;

		bool Matches(const GUID& id, const HYDRAHOOK_ARC_FORMAT& f) const noexcept
		{
			return IsEqualGUID(identity, id) && layout.SampleRate == f.SampleRate &&
				layout.Channels == f.Channels && layout.ChannelMask == f.ChannelMask &&
				layout.SampleFormat == f.SampleFormat && layout.BitsPerSample == f.BitsPerSample &&
				layout.ValidBitsPerSample == f.ValidBitsPerSample && layout.BlockAlign == f.BlockAlign;
		}
	};
	SRWLOCK recoveryLock = SRWLOCK_INIT;
	FormatMap<IAudioRenderClient, RecoveredStream> recoveredStreams;

	// Caller holds formatLock shared. Re-read the live identity and layout on
	// both sides of the packet. Only the generation number is ever reused.
	bool RecoverPacket(IAudioRenderClient* render, HYDRAHOOK_ARC_FORMAT& format) noexcept
	{
		GUID id{};
		HYDRAHOOK_ARC_FORMAT snapshot{};
		if (!CoreAudioHooking::RecoverLayout(recovery, render, id, snapshot))
			return false;
		SrwTryExclusiveLock lock(&recoveryLock);
		if (!lock)
			return false;
		const auto* entry = recoveredStreams.find(render);
		if (entry && entry->Matches(id, snapshot))
			snapshot.StreamId = entry->layout.StreamId;
		else
		{
			snapshot.StreamId = ++generation;
			recoveredStreams.set(render, {id, snapshot});
		}
		snapshot.PacketId = CoreAudioHooking::current.id;
		format = snapshot;
		return true;
	}
}

void CoreAudioHooking::ResetFormats(HYDRAHOOK_ARC_FORMAT mix, AudioSesMatch audioSes) noexcept
{
	ModuleRef retired(nullptr, FreeLibrary);
	SrwExclusiveLock lock(&formatLock);
	retired.swap(pendingImage);
	clients = {};
	services = {};
	recoveredStreams = {};
	audioCatalog.Request(false);
	recovery = audioSes;
	defaultMix = mix;
}

std::optional<std::uint64_t> CoreAudioHooking::RequestCatalog(UINT_PTR get, UINT_PTR release) noexcept
{
	// Keep the probe's implementation mapped until the reader checks the
	// system path and both buffer addresses. Release references outside formatLock.
	HMODULE module{};
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(get), &module))
		return std::nullopt;
	ModuleRef image(module, FreeLibrary);
	SrwExclusiveLock lock(&formatLock);
	if (recovery)
		return std::nullopt;
	image.swap(pendingImage);
	catalogGet = get;
	catalogRelease = release;
	return audioCatalog.Request(true);
}

void CoreAudioHooking::CatalogStartFailed(std::uint64_t request) noexcept
{
	ModuleRef retired(nullptr, FreeLibrary);
	SrwExclusiveLock lock(&formatLock);
	audioCatalog.StartFailed(request);
	if (!audioCatalog.Pending())
		retired.swap(pendingImage);
}

void CoreAudioHooking::ReadPendingCatalog() noexcept
{
	ModuleRef image(nullptr, FreeLibrary);
	std::optional<std::uint64_t> request;
	UINT_PTR get, release;
	{
		SrwExclusiveLock lock(&formatLock);
		request = audioCatalog.Claim();
		if (request)
			image.swap(pendingImage);
		get = catalogGet;
		release = catalogRelease;
	}
	while (request)
	{
		std::optional<AudioSesBuild> entry;
		try
		{
			entry = ReadUserAudioCatalog();
		}
		catch (const std::exception&)
		{
			// Keep the display-only fallback available.
		}
		const auto match = entry ? IdentifyAudioSes(get, release, {&*entry, 1}) : AudioSesMatch{};
		ModuleRef retired(nullptr, FreeLibrary);
		retired.swap(image);
		SrwExclusiveLock lock(&formatLock);
		request = audioCatalog.Finish(*request, match ? entry : std::nullopt);
		if (request)
			image.swap(pendingImage);
		// Finish discards stale results. Borrow only the queue-owned copy,
		// which stays valid under formatLock until the next ResetFormats.
		if (audioCatalog.Entry())
			recovery = {match.base, &*audioCatalog.Entry()};
		get = catalogGet;
		release = catalogRelease;
	}
}

void CoreAudioHooking::RecordInitialization(IUnknown* client, const WAVEFORMATEX* wave,
                                           AUDCLNT_SHAREMODE mode, DWORD flags) noexcept
{
	HYDRAHOOK_ARC_FORMAT format{};
	const bool supported = ParseArcFormat(wave, format);
	format.IsExact = supported;
	format.ShareMode = mode;
	format.StreamFlags = flags;
	SrwExclusiveLock lock(&formatLock);
	if (!client)
	{
		// Cannot identify which previous allocation this stream could alias.
		clients = {};
		return;
	}
	format.StreamId = ++generation;
	clients.set(client, format);
}

void CoreAudioHooking::RecordService(IUnknown* client, IAudioRenderClient* render) noexcept
{
	SrwExclusiveLock lock(&formatLock);
	const auto* format = client ? clients.find(client) : nullptr;
	services.set(render, format ? *format : HYDRAHOOK_ARC_FORMAT{});
}

bool CoreAudioHooking::LookupFormat(IAudioRenderClient* render, HYDRAHOOK_ARC_FORMAT& format, BOOL* recovered) noexcept
{
	SrwTrySharedLock lock(&formatLock);
	if (!lock)
		return false;
	const auto* stream = render ? services.find(render) : nullptr;
	if (stream && stream->IsExact)
	{
		format = *stream;
		if (current.client == render)
			format.PacketId = current.id;
	}
	else if (recovered && recovery && render && current.client == render && current.id &&
	         (!stream || !stream->StreamId) && RecoverPacket(render, format))
		*recovered = TRUE;
	else if (defaultMix.SampleFormat != HydraHookArcUnknown)
		format = defaultMix;
	else
		return false;
	return true;
}
