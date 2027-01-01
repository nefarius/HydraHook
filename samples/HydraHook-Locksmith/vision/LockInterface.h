#pragma once

#include "../solver/PuzzleSolver.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace locksmith::vision
{
	inline constexpr unsigned CalibratedWidth = 1920;
	inline constexpr unsigned CalibratedHeight = 1080;
	inline constexpr std::size_t MinPlates = 4;
	inline constexpr std::size_t MaxPlates = 7;

	struct Point
	{
		int x;
		int y;
	};

	struct RgbFrame
	{
		unsigned width;
		unsigned height;
		std::size_t rowPitch;
		std::span<const std::uint8_t> pixels;
		int originX = 0;
		int originY = 0;
	};

	struct Region
	{
		int x;
		int y;
		int width;
		int height;
	};

	// Covers the difficulty icons, calibrated plate probes and pick counter.
	inline constexpr Region RecognitionRegion{1300, 180, 500, 675};

	enum class Status
	{
		UnsupportedFrame,
		NoMatch,
		Ambiguous,
		Recognized
	};

	using PickCounter = std::array<std::uint32_t, 20>;
	bool PickCounterChanged(const PickCounter& before, const PickCounter& after);

	struct Reading
	{
		Status status;
		Region plateRegion{};
		// A relative geometry score, in [0, 1].
		double confidence = 0;
		State positions;
		std::optional<std::size_t> selected;
		std::optional<PickCounter> pickCounter{};
		bool allIconsDim = false;
	};

	// Calibrated for four- through seven-plate locks at native 1920x1080. Plate order is top to bottom.
	Reading ReadLock(const RgbFrame& frame);
	// Candidate for a caller that can verify an unselected four-plate state against its goal.
	State ReadFourPlateCandidate(const RgbFrame& frame);
	Point PinCenter(std::size_t plateCount, std::size_t plate);
}
