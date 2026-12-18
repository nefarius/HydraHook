#include "ArcFormat.h"

#include <Psapi.h>
#include <cstring>

namespace CoreAudioHooking
{
#if defined(_M_X64) && !defined(_M_ARM64EC)
    namespace
    {
        // AudioSes.dll 10.0.26100.10248 x64. Keep the identity, implementation
        // and layout together. A different build must pass the late-stream test.
        constexpr BYTE CodeView[] = {
            'R', 'S', 'D', 'S', 0x8d, 0x74, 0x19, 0xab, 0x2e, 0xbc, 0x33, 0xd4,
            0x34, 0x95, 0xfe, 0x70, 0x08, 0x74, 0x42, 0x4e, 1, 0, 0, 0
        };
        constexpr size_t RenderTable = 0x12a6c0, GetBuffer = 0x66220, ReleaseBuffer = 0x11260;

        template<class T>
        T Field(const void* object, size_t offset) noexcept
        {
            T value;
            std::memcpy(&value, static_cast<const BYTE*>(object) + offset, sizeof(value));
            return value;
        }

        // Called only during a live packet. The render service owns the descriptor
        // copied by GetRenderService. Never retain or free the borrowed storage.
        bool Snapshot(UINT_PTR base, IAudioRenderClient* render, GUID& identity, WAVEFORMATEXTENSIBLE& wave) noexcept
        {
            __try
            {
                const auto table = Field<UINT_PTR>(render, 0);
                if (table != base + RenderTable ||
                    Field<UINT_PTR>(reinterpret_cast<void*>(table), 24) != base + GetBuffer ||
                    Field<UINT_PTR>(reinterpret_cast<void*>(table), 32) != base + ReleaseBuffer)
                    return false;

                const auto parent = Field<const void*>(render, 0x70);
                const auto format = Field<const WAVEFORMATEX*>(render, 0x90);
                if (!parent || !format || Field<UINT_PTR>(parent, 0) != base + 0x12a2f8 ||
                    Field<UINT_PTR>(parent, 8) != base + 0x12a3a0 ||
                    Field<DWORD>(parent, 0x1e0) != AUDCLNT_SHAREMODE_SHARED ||
                    format->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
                    format->cbSize != sizeof(wave) - sizeof(*format))
                    return false;
                identity = Field<GUID>(parent, 0x210);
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

    bool MatchesAudioSes(const BYTE* image, DWORD size, UINT_PTR get, UINT_PTR release) noexcept
    {
        const auto base = reinterpret_cast<UINT_PTR>(image);
        return image && size == 0x1b4000 && get == base + GetBuffer && release == base + ReleaseBuffer &&
            std::memcmp(image + 0x16fd60, CodeView, sizeof(CodeView)) == 0;
    }
#endif

    UINT_PTR IdentifyAudioSes([[maybe_unused]] UINT_PTR get, [[maybe_unused]] UINT_PTR release) noexcept
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        // The worker still owns the probe client. No file, loader or symbol
        // operations are needed on the audio thread.
        WCHAR path[MAX_PATH]{};
        const auto length = GetSystemDirectoryW(path, ARRAYSIZE(path));
        if (!length || length >= ARRAYSIZE(path) || wcscat_s(path, L"\\AudioSes.dll"))
            return 0;
        const HMODULE module = GetModuleHandleW(path);
        MODULEINFO info{};
        if (module && GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info)) &&
            MatchesAudioSes(static_cast<const BYTE*>(info.lpBaseOfDll), info.SizeOfImage, get, release))
            return reinterpret_cast<UINT_PTR>(module);
#endif
        return 0;
    }

    bool RecoverLayout([[maybe_unused]] UINT_PTR base, [[maybe_unused]] IAudioRenderClient* render,
                       [[maybe_unused]] GUID& identity, [[maybe_unused]] HYDRAHOOK_ARC_FORMAT& format) noexcept
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        WAVEFORMATEXTENSIBLE wave{};
        if (!base || !render || !Snapshot(base, render, identity, wave) || IsEqualGUID(identity, GUID{}))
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
