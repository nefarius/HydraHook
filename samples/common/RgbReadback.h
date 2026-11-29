#pragma once

#include "D3D12FrameCapture.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hydrahook::samples
{
	namespace detail
	{
		inline unsigned char LinearHalfToSrgb(std::uint16_t raw)
		{
			const int exponent = (raw >> 10) & 31;
			const int mantissa = raw & 1023;
			if ((raw & 0x8000) != 0 || (exponent == 31 && mantissa != 0))
				return 0;
			const double value = (std::min)(1.0, exponent == 0 ? std::ldexp(mantissa, -24) :
				std::ldexp(mantissa + 1024, exponent - 25));
			const double srgb = value <= 0.0031308 ? 12.92 * value : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
			return static_cast<unsigned char>(std::lround(srgb * 255));
		}
	}

	inline std::vector<std::uint8_t> ToRgb8(const CapturedFrame& frame)
	{
		const bool bgra = frame.format == DXGI_FORMAT_B8G8R8A8_UNORM;
		std::vector<unsigned char> rgb(static_cast<std::size_t>(frame.width) * 3 * frame.height);
		for (UINT y = 0; y < frame.height; ++y)
		{
			auto* row = rgb.data() + static_cast<std::size_t>(y) * frame.width * 3;
			const auto* source = frame.pixels.data() + static_cast<std::size_t>(y) * frame.rowPitch;
			for (UINT x = 0; x < frame.width; ++x)
			{
				if (frame.format == DXGI_FORMAT_R10G10B10A2_UNORM)
				{
					std::uint32_t packed;
					std::memcpy(&packed, source + x * 4, sizeof(packed));
					for (unsigned channel = 0; channel < 3; ++channel)
					{
						const auto component = (packed >> (10 * channel)) & 1023;
						row[x * 3 + channel] = static_cast<unsigned char>((component * 255 + 511) / 1023);
					}
				}
				else if (frame.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
				{
					std::uint16_t rgba[4];
					std::memcpy(rgba, source + x * 8, sizeof(rgba));
					for (unsigned channel = 0; channel < 3; ++channel)
						row[x * 3 + channel] = detail::LinearHalfToSrgb(rgba[channel]);
				}
				else
				{
					row[x * 3] = std::to_integer<unsigned char>(source[x * 4 + (bgra ? 2 : 0)]);
					row[x * 3 + 1] = std::to_integer<unsigned char>(source[x * 4 + 1]);
					row[x * 3 + 2] = std::to_integer<unsigned char>(source[x * 4 + (bgra ? 0 : 2)]);
				}
			}
		}
		return rgb;
	}
}
