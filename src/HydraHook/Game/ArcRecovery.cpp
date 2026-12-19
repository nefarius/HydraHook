#include "ArcFormat.h"

#include <Psapi.h>
#include <cstring>

namespace CoreAudioHooking
{
#if defined(_M_X64) && !defined(_M_ARM64EC)
    namespace
    {
        template<class T>
        T Field(const void* object, size_t offset) noexcept
        {
            T value;
            std::memcpy(&value, static_cast<const BYTE*>(object) + offset, sizeof(value));
            return value;
        }

        // Called only during a live packet. The render service owns the descriptor
        // copied by GetRenderService. Never retain or free the borrowed storage.
        bool Snapshot(AudioSesMatch match, IAudioRenderClient* render, GUID& identity, WAVEFORMATEXTENSIBLE& wave) noexcept
        {
            __try
            {
                const auto base = match.base;
                const auto& build = *match.build;
                const auto table = Field<UINT_PTR>(render, 0);
                if (table != base + build.renderTable ||
                    Field<UINT_PTR>(reinterpret_cast<void*>(table), 24) != base + build.getBuffer ||
                    Field<UINT_PTR>(reinterpret_cast<void*>(table), 32) != base + build.releaseBuffer)
                    return false;

                const auto parent = Field<const void*>(render, build.layout.parent);
                const auto format = Field<const WAVEFORMATEX*>(render, build.layout.format);
                if (!parent || !format || Field<UINT_PTR>(parent, 0) != base + build.inspectableTable ||
                    Field<UINT_PTR>(parent, 8) != base + build.clientTable ||
                    Field<DWORD>(parent, build.layout.shareMode) != AUDCLNT_SHAREMODE_SHARED ||
                    format->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
                    format->cbSize != sizeof(wave) - sizeof(*format))
                    return false;
                identity = Field<GUID>(parent, build.layout.activity);
                std::memcpy(&wave, format, sizeof(wave));
                return true;
            }
            __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ?
                      EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
            {
                return false;
            }
        }
    }
#endif

    AudioSesMatch IdentifyAudioSes([[maybe_unused]] UINT_PTR get, [[maybe_unused]] UINT_PTR release,
                                   [[maybe_unused]] std::span<const AudioSesBuild> builds) noexcept
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        // Keep the image alive even if the probe has already closed. No loader or symbol
        // operations are needed on the audio thread.
        WCHAR path[MAX_PATH]{};
        const auto length = GetSystemDirectoryW(path, ARRAYSIZE(path));
        if (!length || length >= ARRAYSIZE(path) || wcscat_s(path, L"\\AudioSes.dll"))
            return {};
        HMODULE module{};
        if (!GetModuleHandleExW(0, path, &module))
            return {};
        AudioSesMatch result{};
        MODULEINFO info{};
        if (GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info)))
        {
            // A different image can have an unreadable page at a known CodeView RVA.
            __try
            {
                result = MatchAudioSes(static_cast<const BYTE*>(info.lpBaseOfDll), info.SizeOfImage, get, release, builds);
            }
            __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ?
                      EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
            {
                result = {};
            }
        }
        FreeLibrary(module);
        return result;
#else
        return {};
#endif
    }

    bool RecoverLayout([[maybe_unused]] AudioSesMatch match, [[maybe_unused]] IAudioRenderClient* render,
                       [[maybe_unused]] GUID& identity, [[maybe_unused]] HYDRAHOOK_ARC_FORMAT& format) noexcept
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        WAVEFORMATEXTENSIBLE wave{};
        if (!match || !render || !Snapshot(match, render, identity, wave) || IsEqualGUID(identity, GUID{}))
            return false;
        // Limit recovery to the shared layouts exercised by the synthetic host.
        const auto& w = wave.Format;
        if (w.wFormatTag != WAVE_FORMAT_EXTENSIBLE || w.cbSize != sizeof(wave) - sizeof(w) ||
            (w.nSamplesPerSec != 44100 && w.nSamplesPerSec != 48000) ||
            !((w.nChannels == 1 && wave.dwChannelMask == 4) || (w.nChannels == 2 && wave.dwChannelMask == 3)) ||
            (w.wBitsPerSample != 16 && w.wBitsPerSample != 24 && w.wBitsPerSample != 32) ||
            (wave.Samples.wValidBitsPerSample != w.wBitsPerSample &&
             !(w.wBitsPerSample == 32 && wave.Samples.wValidBitsPerSample == 24)) ||
            w.nAvgBytesPerSec != w.nSamplesPerSec * w.nBlockAlign || !ParseArcFormat(&w, format))
            return false;
        format.ShareMode = AUDCLNT_SHAREMODE_SHARED;
        // The client stores effective flags, not the original Initialize argument.
        format.IsExact = TRUE;
        return true;
#else
        return false;
#endif
    }
}
