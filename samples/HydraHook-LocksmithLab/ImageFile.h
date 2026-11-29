#pragma once

#include "../HydraHook-Locksmith/vision/LockInterface.h"

#include <filesystem>
#include <vector>

namespace locksmith::lab
{
	struct Image
	{
		unsigned width;
		unsigned height;
		std::vector<std::uint8_t> rgb;

		vision::RgbFrame View() const
		{
			return {width, height, width * 3u, rgb};
		}
	};

	Image ReadRgbImage(const std::filesystem::path& path);
}
