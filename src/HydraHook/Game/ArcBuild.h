#pragma once

#include <cstdint>
#include <cstring>
#include <span>

namespace CoreAudioHooking
{
    struct AudioSesLayout
    {
        std::uint32_t parent, format, shareMode, activity;
    };

    // RVAs vary even when the object layout is unchanged. The CodeView prefix
    // contains the RSDS signature, GUID and age in the image's byte order.
    struct AudioSesBuild
    {
        std::uint32_t imageSize, codeViewRva;
        unsigned char codeView[24];
        std::uint32_t getBuffer, releaseBuffer, renderTable, inspectableTable, clientTable;
        AudioSesLayout layout;
    };

    // Only entries that passed --verify-arc-recovery on matching Windows belong here.
    inline constexpr AudioSesBuild VerifiedAudioSes[] = {
        // 10.0.26100.10248 x64
        {0x1b4000, 0x16fd60,
         {0x52, 0x53, 0x44, 0x53, 0x8d, 0x74, 0x19, 0xab, 0x2e, 0xbc, 0x33, 0xd4,
          0x34, 0x95, 0xfe, 0x70, 0x08, 0x74, 0x42, 0x4e, 0x01, 0x00, 0x00, 0x00},
         0x66220, 0x11260, 0x12a6c0, 0x12a2f8, 0x12a3a0,
         {0x70, 0x90, 0x1e0, 0x210}},
        // 10.0.26100.9756 x64
        {0x1b4000, 0x16fce0,
         {0x52, 0x53, 0x44, 0x53, 0xe7, 0xac, 0x5c, 0x27, 0x44, 0xec, 0x26, 0x27,
          0x49, 0x2f, 0x22, 0xe0, 0x59, 0xc4, 0xa7, 0xb0, 0x01, 0x00, 0x00, 0x00},
         0x66220, 0x11260, 0x12a6c0, 0x12a2f8, 0x12a3a0,
         {0x70, 0x90, 0x1e0, 0x210}},
    };

    struct AudioSesMatch
    {
        std::uintptr_t base{};
        const AudioSesBuild* build{};

        explicit operator bool() const noexcept { return base && build; }
    };

    // The returned descriptor borrows storage from the supplied table.
    inline AudioSesMatch MatchAudioSes(const unsigned char* image, std::uint32_t size,
                                      std::uintptr_t get, std::uintptr_t release,
                                      std::span<const AudioSesBuild> builds = VerifiedAudioSes) noexcept
    {
        if (!image)
            return {};
        const auto base = reinterpret_cast<std::uintptr_t>(image);
        const AudioSesBuild* match = nullptr;
        for (const auto& entry : builds)
        {
            if (size != entry.imageSize || entry.getBuffer >= size || entry.releaseBuffer >= size ||
                get != base + entry.getBuffer || release != base + entry.releaseBuffer ||
                entry.codeViewRva > size || size - entry.codeViewRva < sizeof(entry.codeView) ||
                std::memcmp(image + entry.codeViewRva, entry.codeView, sizeof(entry.codeView)) != 0)
                continue;
            if (match)
                return {};
            match = &entry;
        }
        return match ? AudioSesMatch{base, match} : AudioSesMatch{};
    }
}
