#pragma once

#include <HydraHook/Engine/HydraHookD3D12Readback.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace hydrahook::samples
{
	struct ReadbackFrame : HYDRAHOOK_D3D12_READBACK_FRAME
	{
		ReadbackFrame() : HYDRAHOOK_D3D12_READBACK_FRAME{} {}
		~ReadbackFrame() { HydraHookD3D12ReadbackReleaseFrame(this); }
		ReadbackFrame(const ReadbackFrame&) = delete;
		ReadbackFrame& operator=(const ReadbackFrame&) = delete;
	};

	namespace detail
	{
		constexpr std::size_t kBinary16Count = 1u << 16;

		inline unsigned char LinearHalfToSrgbReference(std::uint16_t raw)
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

		inline unsigned char LinearHalfToSrgb(std::uint16_t raw)
		{
			static const auto lut = []
			{
				std::array<unsigned char, kBinary16Count> table{};
				for (std::size_t i = 0; i < table.size(); ++i)
					table[i] = LinearHalfToSrgbReference(static_cast<std::uint16_t>(i));
				return table;
			}();
			return lut[raw];
		}
	}

	inline void CopyRgb8(const HYDRAHOOK_D3D12_READBACK_FRAME& frame, std::uint8_t* destination,
		std::size_t rowStride, bool bgr = false)
	{
		const unsigned red = bgr ? 2 : 0;
		const unsigned blue = bgr ? 0 : 2;
		switch (frame.Format)
		{
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			for (UINT y = 0; y < frame.Height; ++y)
			{
				auto* row = destination + static_cast<std::size_t>(y) * rowStride;
				const auto* source = frame.Pixels + static_cast<std::size_t>(y) * frame.RowPitch;
				for (UINT x = 0; x < frame.Width; ++x)
				{
					std::uint32_t packed;
					std::memcpy(&packed, source + x * 4, sizeof(packed));
					for (unsigned channel = 0; channel < 3; ++channel)
					{
						const auto component = (packed >> (10 * channel)) & 1023;
						row[x * 3 + (bgr ? 2 - channel : channel)] = static_cast<unsigned char>((component * 255 + 511) / 1023);
					}
				}
			}
			break;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			for (UINT y = 0; y < frame.Height; ++y)
			{
				auto* row = destination + static_cast<std::size_t>(y) * rowStride;
				const auto* source = frame.Pixels + static_cast<std::size_t>(y) * frame.RowPitch;
				for (UINT x = 0; x < frame.Width; ++x)
				{
					std::uint16_t rgba[4];
					std::memcpy(rgba, source + x * 8, sizeof(rgba));
					for (unsigned channel = 0; channel < 3; ++channel)
						row[x * 3 + (bgr ? 2 - channel : channel)] = detail::LinearHalfToSrgb(rgba[channel]);
				}
			}
			break;
		default:
		{
			const bool bgra = frame.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
			for (UINT y = 0; y < frame.Height; ++y)
			{
				auto* row = destination + static_cast<std::size_t>(y) * rowStride;
				const auto* source = frame.Pixels + static_cast<std::size_t>(y) * frame.RowPitch;
				for (UINT x = 0; x < frame.Width; ++x)
				{
					row[x * 3 + red] = source[x * 4 + (bgra ? 2 : 0)];
					row[x * 3 + 1] = source[x * 4 + 1];
					row[x * 3 + blue] = source[x * 4 + (bgra ? 0 : 2)];
				}
			}
			break;
		}
		}
	}

	inline void ToRgb8(const HYDRAHOOK_D3D12_READBACK_FRAME& frame, std::vector<std::uint8_t>& rgb)
	{
		const auto stride = static_cast<std::size_t>(frame.Width) * 3;
		rgb.resize(stride * frame.Height);
		CopyRgb8(frame, rgb.data(), stride);
	}

	inline std::vector<std::uint8_t> ToRgb8(const HYDRAHOOK_D3D12_READBACK_FRAME& frame)
	{
		std::vector<std::uint8_t> rgb;
		ToRgb8(frame, rgb);
		return rgb;
	}
}
