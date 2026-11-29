#pragma once

#include "../solver/PuzzleSolver.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace locksmith::vision
{
	inline constexpr unsigned CalibratedWidth = 1920;
	inline constexpr unsigned CalibratedHeight = 1080;

	struct RgbFrame
	{
		unsigned width;
		unsigned height;
		std::size_t rowPitch;
		std::span<const std::uint8_t> pixels;
	};

	struct Region
	{
		int x;
		int y;
		int width;
		int height;
	};

	enum class Status
	{
		UnsupportedFrame,
		NoMatch,
		Ambiguous,
		Recognized
	};

	struct Reading
	{
		Status status;
		Region plateRegion{};
		// A relative geometry score, in [0, 1].
		double confidence = 0;
		State positions;
		std::optional<std::size_t> selected;
	};

	// Calibrated for the six-plate door at native 1920x1080. Plate order is top to bottom.
	Reading ReadSixPlateDoor(const RgbFrame& frame);
}
