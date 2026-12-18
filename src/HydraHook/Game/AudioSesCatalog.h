#pragma once

#include "ArcBuild.h"
#include <filesystem>
#include <optional>

namespace CoreAudioHooking
{
    std::optional<AudioSesBuild> ParseAudioCatalog(std::span<const std::uint8_t> file);
    std::optional<AudioSesBuild> ReadAudioCandidate(const std::filesystem::path& path);
    std::optional<AudioSesBuild> ReadSignedAudioCatalog(const std::filesystem::path& path);
    std::optional<AudioSesBuild> ReadUserAudioCatalog();
}
