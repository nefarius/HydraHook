#include <Windows.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include "HydraHook/Engine/HydraHookCoreAudio.h"
#include "Game/ArcFormat.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace
{
    using Microsoft::WRL::ComPtr;
    int failures = 0;
    bool recoveryVerified = false;

    bool Check(bool passed, const char* expression, int line, HRESULT hr = S_OK)
    {
        if (!passed)
        {
            std::fprintf(stderr, "FAIL %s:%d: %s", __FILE__, line, expression);
            if (FAILED(hr))
                std::fprintf(stderr, " (0x%08lX)", static_cast<DWORD>(hr));
            std::fputc('\n', stderr);
            ++failures;
        }
        return passed;
    }

#define CHECK_AUDIO(expr) Check(!!(expr), #expr, __LINE__)
#define CHECK_HR(expr) CheckHr((expr), #expr, __LINE__)

    bool CheckHr(HRESULT hr, const char* expression, int line)
    {
        return Check(SUCCEEDED(hr), expression, line, hr);
    }

    WAVEFORMATEX Stereo(WORD tag, WORD bits)
    {
        const WORD align = static_cast<WORD>(2 * bits / 8);
        return {tag, 2, 48000, 48000UL * align, align, bits, 0};
    }

    void TestFormats()
    {
        HYDRAHOOK_ARC_FORMAT format{};
        HYDRAHOOK_ARC_FORMAT_INIT(&format);
        CHECK_AUDIO(format.Size == sizeof(format) && format.SampleFormat == HydraHookArcUnknown);
        CHECK_AUDIO(!format.IsExact && !format.StreamId);
        CHECK_AUDIO(!HydraHookEngineGetARCFormat(nullptr, &format));
        CHECK_AUDIO(!ParseArcFormat(nullptr, format));

        const struct
        {
            WORD tag;
            WORD bits;
            HYDRAHOOK_ARC_SAMPLE_FORMAT expected;
        } cases[] = {
            {WAVE_FORMAT_PCM, 8, HydraHookArcPcm8},
            {WAVE_FORMAT_PCM, 16, HydraHookArcPcm16},
            {WAVE_FORMAT_PCM, 24, HydraHookArcPcm24},
            {WAVE_FORMAT_PCM, 32, HydraHookArcPcm32},
            {WAVE_FORMAT_IEEE_FLOAT, 32, HydraHookArcFloat32}
        };
        for (const auto& test : cases)
        {
            const auto wave = Stereo(test.tag, test.bits);
            CHECK_AUDIO(ParseArcFormat(&wave, format));
            CHECK_AUDIO(format.SampleFormat == test.expected);
            CHECK_AUDIO(format.SampleRate == 48000 && format.Channels == 2);
            CHECK_AUDIO(format.BitsPerSample == test.bits && format.ValidBitsPerSample == test.bits);
            CHECK_AUDIO(format.BlockAlign == wave.nBlockAlign && format.ChannelMask == 0);
        }

        WAVEFORMATEXTENSIBLE ext{};
        ext.Format = Stereo(WAVE_FORMAT_EXTENSIBLE, 32);
        ext.Format.cbSize = sizeof(ext) - sizeof(ext.Format);
        ext.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        ext.Samples.wValidBitsPerSample = 24;
        ext.SubFormat = GUID{STATIC_KSDATAFORMAT_SUBTYPE_PCM};
        CHECK_AUDIO(ParseArcFormat(&ext.Format, format));
        CHECK_AUDIO(format.SampleFormat == HydraHookArcPcm32 && format.BitsPerSample == 32);
        CHECK_AUDIO(format.ValidBitsPerSample == 24 && format.ChannelMask == ext.dwChannelMask);
        ext.Samples.wValidBitsPerSample = 33;
        CHECK_AUDIO(!ParseArcFormat(&ext.Format, format));
        ext.Samples.wValidBitsPerSample = 32;
        ext.SubFormat = GUID{STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT};
        CHECK_AUDIO(ParseArcFormat(&ext.Format, format) && format.SampleFormat == HydraHookArcFloat32);
        --ext.Format.cbSize;
        CHECK_AUDIO(!ParseArcFormat(&ext.Format, format));
        ++ext.Format.cbSize;
        ext.SubFormat = GUID{};
        CHECK_AUDIO(!ParseArcFormat(&ext.Format, format));

        auto invalid = Stereo(WAVE_FORMAT_IEEE_FLOAT, 16);
        CHECK_AUDIO(!ParseArcFormat(&invalid, format));
        invalid = Stereo(WAVE_FORMAT_PCM, 16);
        invalid.nBlockAlign = 1;
        CHECK_AUDIO(!ParseArcFormat(&invalid, format));
        invalid = Stereo(WAVE_FORMAT_PCM, 16);
        invalid.nSamplesPerSec = 0;
        CHECK_AUDIO(!ParseArcFormat(&invalid, format));
    }

    void TestFormatLookup()
    {
        // The registry only uses COM addresses as keys; no endpoint is needed.
        ULONG_PTR key1{}, key2{};
        auto* client = reinterpret_cast<IAudioClient*>(&key1);
        auto* render = reinterpret_cast<IAudioRenderClient*>(&key2);
        const auto mix = Stereo(WAVE_FORMAT_IEEE_FLOAT, 32);
        const auto pcm = Stereo(WAVE_FORMAT_PCM, 16);
        HYDRAHOOK_ARC_FORMAT fallback{}, format{};
        CHECK_AUDIO(ParseArcFormat(&mix, fallback));
        CoreAudioHooking::ResetFormats(fallback);
        CHECK_AUDIO(!HydraHookEngineGetARCFormat(nullptr, &format));
        HYDRAHOOK_ARC_FORMAT_INIT(&format);
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format));
        CHECK_AUDIO(!format.IsExact && !format.StreamId && format.SampleFormat == HydraHookArcFloat32);

        CoreAudioHooking::RecordInitialization(client, &pcm, AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK);
        CoreAudioHooking::RecordService(client, render);
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format));
        CHECK_AUDIO(format.IsExact && format.StreamId && format.SampleFormat == HydraHookArcPcm16);
        CHECK_AUDIO(format.ShareMode == AUDCLNT_SHAREMODE_EXCLUSIVE && format.StreamFlags == AUDCLNT_STREAMFLAGS_EVENTCALLBACK);
        const UINT64 original = format.StreamId;
        CHECK_AUDIO(!format.PacketId);
        const auto first = CoreAudioHooking::Acquire(render);
        {
            CoreAudioHooking::PacketScope post(first);
            CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format) && format.PacketId == first.id && first.id);
        }
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format) && !format.PacketId);
        // The engine observes both calls even if neither callback can run.
        CHECK_AUDIO(CoreAudioHooking::Consume(render).id == first.id);
        const auto second = CoreAudioHooking::Acquire(render);
        {
            CoreAudioHooking::PacketScope pre(CoreAudioHooking::Consume(render));
            CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format) && format.PacketId == second.id);
            CHECK_AUDIO(second.id && second.id != first.id);
        }
        CHECK_AUDIO(!CoreAudioHooking::Consume(render).id);

        // Address reuse must not carry the previous stream's identity or exactness.
        CoreAudioHooking::RecordInitialization(client, &mix, AUDCLNT_SHAREMODE_SHARED, 0);
        CoreAudioHooking::RecordService(client, render);
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format));
        CHECK_AUDIO(format.IsExact && format.StreamId && format.StreamId != original);
        const auto unsupported = Stereo(WAVE_FORMAT_IEEE_FLOAT, 64);
        CoreAudioHooking::RecordInitialization(client, &unsupported, AUDCLNT_SHAREMODE_SHARED, 0);
        CoreAudioHooking::RecordService(client, render);
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &format));
        CHECK_AUDIO(!format.IsExact && !format.StreamId);
        CoreAudioHooking::ResetFormats();
        CHECK_AUDIO(!HydraHookEngineGetARCFormat(render, &format));
    }

    void TestCatalogProbeLifetime()
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        using namespace CoreAudioHooking;
        const auto probe = LoadLibraryExW(L"AudioSes.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!probe)
            return;
        ResetFormats();
        const auto address = reinterpret_cast<UINT_PTR>(probe);
        const auto first = RequestCatalog(address, address);
        const auto latest = RequestCatalog(address, address);
        CHECK_AUDIO(first && latest && first != latest);
        FreeLibrary(probe);
        if (first)
            CatalogStartFailed(*first);
        CHECK_AUDIO(GetModuleHandleW(L"AudioSes.dll") == probe);
        if (latest)
            CatalogStartFailed(*latest);
        ResetFormats();
#endif
    }

    void TestRecovery()
    {
        using namespace CoreAudioHooking;
        HYDRAHOOK_ARC_FORMAT f{}, mix{};
        BOOL recovered = TRUE;
        CHECK_AUDIO(!HydraHookEngineGetARCFormatWithRecovery(nullptr, &f, &recovered) && !recovered);
        HYDRAHOOK_ARC_FORMAT_INIT(&f);
        CHECK_AUDIO(!HydraHookEngineGetARCFormatWithRecovery(nullptr, &f, nullptr));
        const auto stereo = Stereo(WAVE_FORMAT_IEEE_FLOAT, 32);
        CHECK_AUDIO(ParseArcFormat(&stereo, mix));

        // Model the tested x64 ABI without requiring any particular Windows build.
        UINT_PTR service[20]{};
        auto* render = reinterpret_cast<IAudioRenderClient*>(service);
        PacketScope packet({render, 43});
        ResetFormats(mix);
        auto lookup = [&] { return HydraHookEngineGetARCFormatWithRecovery(render, &f, &recovered); };
        auto fallback = [&] { return lookup() && !recovered && !f.IsExact && !f.PacketId && !f.StreamId; };
        CHECK_AUDIO(fallback());
#if defined(_M_X64) && !defined(_M_ARM64EC)
        UINT_PTR parent[68]{};
        constexpr DWORD imageSize = 0x1b4000;
        auto image = std::make_unique<BYTE[]>(imageSize);
        const auto base = reinterpret_cast<UINT_PTR>(image.get());
        const auto get = base + 0x66220, release = base + 0x11260;
        auto matches = [&] { return MatchAudioSes(image.get(), imageSize, get, release); };
        CHECK_AUDIO(!matches());
        const BYTE rsds[] = {'R','S','D','S',0x8d,0x74,0x19,0xab,0x2e,0xbc,0x33,0xd4,
                             0x34,0x95,0xfe,0x70,0x08,0x74,0x42,0x4e,1,0,0,0};
        std::memcpy(image.get() + 0x16fd60, rsds, sizeof(rsds));
        CHECK_AUDIO(matches());
        CHECK_AUDIO(!MatchAudioSes(image.get(), imageSize, release, get));
        CHECK_AUDIO(!MatchAudioSes(image.get(), imageSize - 1, get, release));
        ++image[0x16fd60 + 20];
        CHECK_AUDIO(!matches());
        --image[0x16fd60 + 20];

        // 26100.9756 shares both methods and image size with 26100.10248.
        // Match each at its own CodeView location and reject conflicting identities.
        const BYTE older[] = {'R','S','D','S',0xe7,0xac,0x5c,0x27,0x44,0xec,0x26,0x27,
                              0x49,0x2f,0x22,0xe0,0x59,0xc4,0xa7,0xb0,1,0,0,0};
        std::memcpy(image.get() + 0x16fce0, older, sizeof(older));
        CHECK_AUDIO(!matches());
        std::memset(image.get() + 0x16fd60, 0, sizeof(rsds));
        const auto olderMatch = matches();
        CHECK_AUDIO(olderMatch && olderMatch.build->codeViewRva == 0x16fce0);
        std::memset(image.get() + 0x16fce0, 0, sizeof(older));
        std::memcpy(image.get() + 0x16fd60, rsds, sizeof(rsds));

        // A synthetic identity can share a layout while its methods and debug data move.
        AudioSesBuild builds[] = {VerifiedAudioSes[0], VerifiedAudioSes[0]};
        auto& next = builds[1];
        next.codeViewRva += 64;
        ++next.codeView[4];
        next.getBuffer += 16;
        std::memcpy(image.get() + next.codeViewRva, next.codeView, sizeof(next.codeView));
        auto selectBuild = [&] { return MatchAudioSes(image.get(), imageSize, get + 16, release, builds); };
        CHECK_AUDIO(selectBuild().build == &next);
        CHECK_AUDIO(!MatchAudioSes(image.get(), imageSize, get + 16, release));
        builds[0] = next;
        CHECK_AUDIO(!selectBuild()); // ambiguous
        next.codeViewRva = imageSize - 1;
        CHECK_AUDIO(selectBuild().build == &builds[0]);
        builds[0] = next;
        CHECK_AUDIO(!selectBuild()); // truncated CodeView

        WAVEFORMATEXTENSIBLE wave{};
        wave.Format = Stereo(WAVE_FORMAT_EXTENSIBLE, 32);
        wave.Format.cbSize = 22;
        wave.Samples.wValidBitsPerSample = 24;
        wave.dwChannelMask = 3;
        wave.SubFormat = GUID{STATIC_KSDATAFORMAT_SUBTYPE_PCM};
        service[0] = base + 0x12a6c0;
        service[0x70 / 8] = reinterpret_cast<UINT_PTR>(parent);
        service[0x90 / 8] = reinterpret_cast<UINT_PTR>(&wave);
        parent[0] = base + 0x12a2f8;
        parent[1] = base + 0x12a3a0;
        parent[0x210 / 8] = 123;
        std::memcpy(image.get() + 0x12a6c0 + 24, &get, sizeof(get));
        std::memcpy(image.get() + 0x12a6c0 + 32, &release, sizeof(release));
        CHECK_AUDIO(fallback()); // unknown build, even with plausible objects
        ResetFormats(mix, matches());
        CHECK_AUDIO(HydraHookEngineGetARCFormat(render, &f) && !f.IsExact);
        {
            PacketScope outside(Packet{});
            CHECK_AUDIO(fallback());
        }
        CHECK_AUDIO(lookup() && recovered && f.IsExact && f.PacketId == 43 && f.StreamId &&
                    f.SampleFormat == HydraHookArcPcm32 && f.ValidBitsPerSample == 24 && !f.StreamFlags);
        const auto first = f.StreamId;
        CHECK_AUDIO(lookup() && f.StreamId == first);
        ++parent[0x210 / 8];
        CHECK_AUDIO(lookup() && recovered && f.StreamId != first);
        const auto second = f.StreamId;
        wave.Samples.wValidBitsPerSample = 32;
        wave.SubFormat = GUID{STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT};
        CHECK_AUDIO(lookup() && recovered && f.StreamId != second && f.SampleFormat == HydraHookArcFloat32);
        wave.Format.nBlockAlign = 4;
        CHECK_AUDIO(fallback());
        wave.Format.nBlockAlign = 8;
        parent[0x1e0 / 8] = AUDCLNT_SHAREMODE_EXCLUSIVE;
        CHECK_AUDIO(fallback());
        parent[0x1e0 / 8] = 0;
        parent[0x210 / 8] = 0;
        CHECK_AUDIO(fallback());
        parent[0x210 / 8] = 123;
        ++service[0];
        CHECK_AUDIO(fallback());
        --service[0];
        const auto unsupported = Stereo(WAVE_FORMAT_IEEE_FLOAT, 64);
        RecordInitialization(render, &unsupported, AUDCLNT_SHAREMODE_SHARED, 0);
        RecordService(render, render);
        CHECK_AUDIO(fallback());
#endif
        RecordInitialization(render, &stereo, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST);
        RecordService(render, render);
        CHECK_AUDIO(lookup() && !recovered && f.IsExact && f.StreamFlags == AUDCLNT_STREAMFLAGS_NOPERSIST);
        ResetFormats();
        CHECK_AUDIO(!lookup() && !recovered);
    }

    void TestCallResult()
    {
        HYDRAHOOK_EVT_POST_EXTENSION outer{}, inner{};
        HRESULT result{};
        CHECK_AUDIO(!HydraHookEngineGetARCCallResult(&outer, &result));
        {
            ArcPostCallbackScope first(&outer, AUDCLNT_E_BUFFER_TOO_LARGE);
            CHECK_AUDIO(!HydraHookEngineGetARCCallResult(&inner, &result));
            CHECK_AUDIO(HydraHookEngineGetARCCallResult(&outer, &result) && result == AUDCLNT_E_BUFFER_TOO_LARGE);
            std::thread other([&]
            {
                HRESULT unrelated{};
                CHECK_AUDIO(!HydraHookEngineGetARCCallResult(&outer, &unrelated));
            });
            other.join();
            {
                ArcPostCallbackScope second(&inner, S_FALSE);
                CHECK_AUDIO(HydraHookEngineGetARCCallResult(&inner, &result) && result == S_FALSE);
            }
            CHECK_AUDIO(HydraHookEngineGetARCCallResult(&outer, &result) && result == AUDCLNT_E_BUFFER_TOO_LARGE);
        }
        CHECK_AUDIO(!HydraHookEngineGetARCCallResult(&outer, &result));
    }

    // WASAPI calls and their post callbacks are synchronous on the issuing thread.
    struct Observation
    {
        IAudioRenderClient* client{};
        UINT32 frames{};
        DWORD flags{};
        HRESULT result{};
        BOOL available{};
    };
    thread_local Observation got, released;
    thread_local UINT64 acquiredId{}, releasingId{};

    struct Layout
    {
        HYDRAHOOK_ARC_FORMAT format{};
        BOOL recovered{};

        void Observe(IAudioRenderClient* client)
        {
            HYDRAHOOK_ARC_FORMAT_INIT(&format);
            CHECK_AUDIO(HydraHookEngineGetARCFormatWithRecovery(client, &format, &recovered));
        }
    };
    thread_local Layout afterGet, beforeRelease;

    UINT64 PacketId(IAudioRenderClient* client)
    {
        HYDRAHOOK_ARC_FORMAT format;
        HYDRAHOOK_ARC_FORMAT_INIT(&format);
        return HydraHookEngineGetARCFormat(client, &format) ? format.PacketId : 0;
    }

    void PostGet(IAudioRenderClient* client, UINT32 frames, BYTE**, PHYDRAHOOK_EVT_POST_EXTENSION post)
    {
        got = {client, frames};
        got.available = HydraHookEngineGetARCCallResult(post, &got.result);
        acquiredId = PacketId(client);
        afterGet.Observe(client);
    }

    void PreRelease(IAudioRenderClient* client, UINT32, DWORD, PHYDRAHOOK_EVT_PRE_EXTENSION)
    {
        releasingId = PacketId(client);
        beforeRelease.Observe(client);
    }

    void PostRelease(IAudioRenderClient* client, UINT32 frames, DWORD flags, PHYDRAHOOK_EVT_POST_EXTENSION post)
    {
        released = {client, frames, flags};
        released.available = HydraHookEngineGetARCCallResult(post, &released.result);
    }

    void ExerciseStream(IAudioClient* client, const WAVEFORMATEX* mix, ComPtr<IAudioRenderClient>& render)
    {
        HYDRAHOOK_ARC_FORMAT format{};
        CHECK_AUDIO(!HydraHookEngineGetARCFormat(nullptr, &format)); // Missing Size.
        HYDRAHOOK_ARC_FORMAT_INIT(&format);
        CHECK_AUDIO(HydraHookEngineGetARCFormat(nullptr, &format));
        CHECK_AUDIO(!format.IsExact && !format.StreamId && format.SampleRate == mix->nSamplesPerSec);

        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_NOPERSIST;
        if (!CHECK_HR(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, mix, nullptr)) ||
            !CHECK_HR(client->GetService(IID_PPV_ARGS(render.GetAddressOf()))))
            return;

        CHECK_AUDIO(HydraHookEngineGetARCFormat(render.Get(), &format));
        CHECK_AUDIO(format.IsExact && format.StreamId != 0);
        CHECK_AUDIO(format.ShareMode == AUDCLNT_SHAREMODE_SHARED && format.StreamFlags == flags);
        CHECK_AUDIO(format.SampleRate == mix->nSamplesPerSec && format.Channels == mix->nChannels);
        CHECK_AUDIO(format.BitsPerSample == mix->wBitsPerSample && format.BlockAlign == mix->nBlockAlign);
        CHECK_AUDIO(format.SampleFormat != HydraHookArcUnknown);

        UINT32 capacity{};
        if (!CHECK_HR(client->GetBufferSize(&capacity)) || !CHECK_AUDIO(capacity > 0))
            return;

        BYTE* data = nullptr;
        const HRESULT oversized = render->GetBuffer(capacity + 1, &data);
        CHECK_AUDIO(FAILED(oversized));
        CHECK_AUDIO(got.client == render.Get() && got.frames == capacity + 1);
        CHECK_AUDIO(got.available && got.result == oversized);
        CHECK_AUDIO(!acquiredId);
        if (SUCCEEDED(oversized))
        {
            render->ReleaseBuffer(0, AUDCLNT_BUFFERFLAGS_SILENT);
            return;
        }

        // Never start the stream or write samples. Release immediately, before assertions.
        const HRESULT get = render->GetBuffer(1, &data);
        if (!CHECK_HR(get))
            return;
        const HRESULT release = render->ReleaseBuffer(1, AUDCLNT_BUFFERFLAGS_SILENT);
        CHECK_HR(release);
        CHECK_AUDIO(!afterGet.recovered && !beforeRelease.recovered &&
                    afterGet.format.StreamId == format.StreamId && beforeRelease.format.StreamId == format.StreamId);
        CHECK_AUDIO(acquiredId && acquiredId == releasingId && !PacketId(render.Get()));
        CHECK_AUDIO(got.client == render.Get() && got.frames == 1 && got.available && got.result == get);
        CHECK_AUDIO(released.client == render.Get() && released.frames == 1);
        CHECK_AUDIO(released.flags == AUDCLNT_BUFFERFLAGS_SILENT && released.available && released.result == release);
    }

    bool EndpointAvailable(HRESULT hr)
    {
        if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
            hr == HRESULT_FROM_WIN32(ERROR_SERVICE_DISABLED) || hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE))
        {
            std::printf("SKIP WASAPI smoke: no default render endpoint or audio service (0x%08lX)\n",
                        static_cast<DWORD>(hr));
            return false;
        }
        return CHECK_HR(hr);
    }

    void TestLateProcessAudio(IMMDevice* endpoint, WAVEFORMATEX* mix)
    {
        OSVERSIONINFOW version{};
        version.dwOSVersionInfoSize = sizeof(version);
        const auto getVersion = reinterpret_cast<LONG (WINAPI*)(OSVERSIONINFOW*)>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        if (getVersion && getVersion(&version) == 0 && version.dwBuildNumber < 20348)
        {
            std::printf("SKIP process audio: unsupported Windows build %lu\n", version.dwBuildNumber);
            return;
        }
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        if (!CHECK_HR(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(client.GetAddressOf()))) ||
            !CHECK_HR(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, nullptr)) ||
            !CHECK_HR(client->GetService(IID_PPV_ARGS(&render))) || !CHECK_HR(client->Start()))
            return;

        HYDRAHOOK_PROCESS_AUDIO capture{};
        if (!CHECK_HR(HydraHookProcessAudioStart(&capture)))
            return;
        HYDRAHOOK_AUDIO_FRAME frames[512]{};
        UINT32 count{}, capacity{};
        CHECK_HR(client->GetBufferSize(&capacity));
        const auto deadline = GetTickCount64() + 5000;
        HRESULT hr = S_FALSE;
        while (GetTickCount64() < deadline)
        {
            UINT32 padding{};
            BYTE* bytes{};
            if (!CHECK_HR(client->GetCurrentPadding(&padding)))
                break;
            if (padding < capacity &&
                (!CHECK_HR(render->GetBuffer(capacity - padding, &bytes)) ||
                 !CHECK_HR(render->ReleaseBuffer(capacity - padding, AUDCLNT_BUFFERFLAGS_SILENT))))
                break;
            hr = HydraHookProcessAudioRead(capture, frames, 512, &count, nullptr);
            if (hr != S_FALSE)
                break;
            Sleep(10);
        }
        client->Stop();
        // RequestStop is idempotent and keeps the handle valid for the reader.
        std::thread cancel([capture] {
            HydraHookProcessAudioRequestStop(capture);
            HydraHookProcessAudioRequestStop(capture);
        });
        UINT32 remaining{};
        CHECK_HR(HydraHookProcessAudioRead(capture, frames, 512, &remaining, nullptr));
        cancel.join();
        HydraHookProcessAudioStop(capture);
        CHECK_AUDIO(hr == S_OK && count > 0 && count <= 512);

        // Overlap activations and retire them in reverse order. Stop must
        // tolerate another session using the same COM callback thread.
        HYDRAHOOK_PROCESS_AUDIO pending[4]{};
        for (auto& session : pending)
            CHECK_HR(HydraHookProcessAudioStart(&session));
        for (int attempt = 3; attempt >= 0; --attempt)
        {
            HydraHookProcessAudioStop(pending[attempt]);
            Sleep(1);
        }
    }

    struct EarlyStream
    {
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        WAVEFORMATEX requested{};
        UINT64 generation{};

        bool Start(IMMDevice* device, WAVEFORMATEX wave)
        {
            requested = wave;
            constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            if (!CHECK_HR(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(client.GetAddressOf()))) ||
                !CHECK_HR(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &requested, nullptr)) ||
                !CHECK_HR(client->GetService(IID_PPV_ARGS(&render))))
                return false;
            BYTE* bytes{};
            return CHECK_HR(render->GetBuffer(48, &bytes)) &&
                   CHECK_HR(render->ReleaseBuffer(48, AUDCLNT_BUFFERFLAGS_SILENT)) && CHECK_HR(client->Start());
        }

        void CheckPacket()
        {
            BYTE* bytes{};
            if (!CHECK_HR(render->GetBuffer(48, &bytes)))
                return;
            CHECK_HR(render->ReleaseBuffer(48, AUDCLNT_BUFFERFLAGS_SILENT));
            CHECK_AUDIO(got.client == render.Get() && released.client == render.Get());
            CHECK_AUDIO(!acquiredId && !releasingId); // legacy API
            HYDRAHOOK_ARC_FORMAT expected{};
            CHECK_AUDIO(ParseArcFormat(&requested, expected));
            const auto& f = afterGet.format;
            CHECK_AUDIO(afterGet.recovered && beforeRelease.recovered);
            CHECK_AUDIO(f.StreamId && f.StreamId == beforeRelease.format.StreamId);
            CHECK_AUDIO(f.PacketId && f.PacketId == beforeRelease.format.PacketId);
            CHECK_AUDIO(!generation || f.StreamId == generation);
            generation = f.StreamId;
            for (const auto& observed : {afterGet.format, beforeRelease.format})
            {
                CHECK_AUDIO(observed.IsExact && observed.SampleFormat == expected.SampleFormat &&
                            observed.SampleRate == expected.SampleRate && observed.Channels == expected.Channels &&
                            observed.BlockAlign == expected.BlockAlign && observed.BitsPerSample == expected.BitsPerSample &&
                            observed.ValidBitsPerSample == expected.ValidBitsPerSample &&
                            observed.ChannelMask == (expected.Channels == 1 ? 4u : 3u) &&
                            observed.ShareMode == AUDCLNT_SHAREMODE_SHARED && !observed.StreamFlags);
            }
        }

        ~EarlyStream() { if (client) client->Stop(); }
    };

    void TestLiveAudio(bool (*waitForRunning)(HMODULE), bool verifyRecovery,
                        const CoreAudioHooking::AudioSesBuild* candidate)
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> endpoint;
        ComPtr<IAudioClient> client;
        if (!EndpointAvailable(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                IID_PPV_ARGS(enumerator.GetAddressOf()))) ||
            !EndpointAvailable(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, endpoint.GetAddressOf())) ||
            !EndpointAvailable(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                  reinterpret_cast<void**>(client.GetAddressOf()))))
            return;

        WAVEFORMATEX* wave = nullptr;
        const HRESULT hr = client->GetMixFormat(&wave);
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> mix(wave, CoTaskMemFree);
        if (!EndpointAvailable(hr) || !CHECK_AUDIO(mix != nullptr))
            return;

        EarlyStream early[3];
        if (verifyRecovery)
        {
            const WAVEFORMATEX mono{WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0};
            if (!early[0].Start(endpoint.Get(), mono) ||
                !early[1].Start(endpoint.Get(), Stereo(WAVE_FORMAT_IEEE_FLOAT, 32)) ||
                !early[2].Start(endpoint.Get(), Stereo(WAVE_FORMAT_PCM, 32)))
                return;
        }
        else
            TestLateProcessAudio(endpoint.Get(), mix.get());
        const HMODULE host = GetModuleHandleW(nullptr);
        HYDRAHOOK_ENGINE_CONFIG config;
        HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
        config.Logging.IsEnabled = FALSE;
        config.CoreAudio.HookCoreAudio = TRUE;
        config.Shutdown.DisableThreadQuitMonitoring = TRUE;
        PHYDRAHOOK_ENGINE engine = nullptr;
        if (!CHECK_AUDIO(HydraHookEngineCreate(host, &config, &engine) == HYDRAHOOK_ERROR_NONE && engine))
            return;

        ComPtr<IAudioRenderClient> render;
        if (CHECK_AUDIO(waitForRunning(host)))
        {
            HYDRAHOOK_ARC_EVENT_CALLBACKS callbacks;
            HYDRAHOOK_ARC_EVENT_CALLBACKS_INIT(&callbacks);
            callbacks.EvtHydraHookARCPostGetBuffer = PostGet;
            callbacks.EvtHydraHookARCPreReleaseBuffer = PreRelease;
            callbacks.EvtHydraHookARCPostReleaseBuffer = PostRelease;
            HydraHookEngineSetARCEventCallbacks(engine, &callbacks);
            if (verifyRecovery)
            {
                if (candidate)
                {
                    // Replace all built-in or local matches, including on mismatch.
                    const auto methods = *reinterpret_cast<UINT_PTR**>(early[0].render.Get());
                    const auto match = CoreAudioHooking::IdentifyAudioSes(methods[3], methods[4], {candidate, 1});
                    CHECK_AUDIO(static_cast<bool>(match));
                    HYDRAHOOK_ARC_FORMAT endpointMix{};
                    CHECK_AUDIO(ParseArcFormat(mix.get(), endpointMix));
                    CoreAudioHooking::ResetFormats(endpointMix, match);
                }
                for (int pass = 0; pass < 8; ++pass)
                {
                    for (auto& stream : early)
                        stream.CheckPacket();
                    Sleep(5);
                }
                CHECK_AUDIO(early[0].generation != early[1].generation &&
                            early[0].generation != early[2].generation &&
                            early[1].generation != early[2].generation);
                std::printf("Late WASAPI generations (mono PCM16, stereo float32, stereo PCM32): %llu %llu %llu\n",
                            early[0].generation, early[1].generation, early[2].generation);
                if (!failures)
                    recoveryVerified = true;
            }
            ExerciseStream(client.Get(), mix.get(), render);
        }
        CHECK_AUDIO(HydraHookEngineUnhook(engine) == HYDRAHOOK_ERROR_NONE);
        HYDRAHOOK_ARC_FORMAT cleared;
        HYDRAHOOK_ARC_FORMAT_INIT(&cleared);
        CHECK_AUDIO(!HydraHookEngineGetARCFormat(render.Get(), &cleared));
        CHECK_AUDIO(HydraHookEngineDestroy(host) == HYDRAHOOK_ERROR_NONE);
    }
}

int RunCoreAudioTests(bool (*waitForRunning)(HMODULE), bool verifyRecovery,
                        const CoreAudioHooking::AudioSesBuild* candidate)
{
    UINT32 count = 42;
    CHECK_AUDIO(HydraHookProcessAudioStart(nullptr) == E_POINTER);
    CHECK_AUDIO(HydraHookProcessAudioRead(nullptr, nullptr, 0, &count, nullptr) == E_INVALIDARG && count == 0);
    HydraHookProcessAudioRequestStop(nullptr);
    HydraHookProcessAudioStop(nullptr);
    TestFormats();
    TestFormatLookup();
    TestCatalogProbeLifetime();
    TestRecovery();
    TestCallResult();
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (hr == RPC_E_CHANGED_MODE || CHECK_HR(hr))
        TestLiveAudio(waitForRunning, verifyRecovery, candidate);
    CHECK_AUDIO(!verifyRecovery || recoveryVerified);
    if (SUCCEEDED(hr))
        CoUninitialize();
    return failures;
}
