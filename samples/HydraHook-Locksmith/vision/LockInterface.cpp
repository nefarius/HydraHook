#include "LockInterface.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace locksmith::vision
{
	namespace
	{
		constexpr Region PlateRegion{1330, 245, 440, 335};
		constexpr int Limit = 3;
		constexpr double MinGeometryScore = 135;
		constexpr double MinScoreGap = 100;
		constexpr double MaxHoleScore = 80;

		struct PlateTrack
		{
			double x;
			double y;
			double stepX;
			double stepY;
			double curveX;
			double curveY;
		};

		// Fixed pins, plus the projected spacing of the holes along each plate.
		constexpr std::array SixTracks{
			PlateTrack{287.6, 108.0, 20.15, 11.10, .11, .15},
			PlateTrack{259.5, 125.4, 20.10, 11.35, .13, .13},
			PlateTrack{230.0, 143.1, 19.85, 11.30, .11, .10},
			PlateTrack{200.3, 161.3, 20.22, 11.70, .13, .11},
			PlateTrack{170.2, 180.5, 20.45, 12.05, .10, .14},
			PlateTrack{138.8, 198.4, 20.65, 12.30, .15, .18}
		};

		constexpr PlateTrack Interpolate(const PlateTrack& a, const PlateTrack& b, double t)
		{
			return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t), std::lerp(a.stepX, b.stepX, t),
				std::lerp(a.stepY, b.stepY, t), std::lerp(a.curveX, b.curveX, t), std::lerp(a.curveY, b.curveY, t)};
		}

		// Seven plates share the five inner tracks and add one track at each end.
		constexpr auto SevenTracks = [] {
			std::array<PlateTrack, MaxPlates> tracks{};
			tracks.front() = Interpolate(SixTracks[0], SixTracks[1], -.5);
			for (std::size_t i = 0; i + 1 < SixTracks.size(); ++i)
				tracks[i + 1] = Interpolate(SixTracks[i], SixTracks[i + 1], .5);
			tracks.back() = Interpolate(SixTracks[4], SixTracks[5], 1.5);
			return tracks;
		}();
		constexpr auto FourTracks = std::span(SixTracks).subspan<1, 4>();
		constexpr auto FiveTracks = std::span(SevenTracks).subspan<1, 5>();

		Point Project(const PlateTrack& track, double offset)
		{
			return {
				PlateRegion.x + static_cast<int>(std::lround(track.x + offset * (track.stepX + offset * track.curveX))),
				PlateRegion.y + static_cast<int>(std::lround(track.y + offset * (track.stepY + offset * track.curveY)))
			};
		}

		enum class Channel
		{
			Luma,
			BlueMinusRed
		};

		const std::uint8_t* PixelAt(const RgbFrame& frame, int x, int y)
		{
			return frame.pixels.data() + static_cast<std::size_t>(y - frame.originY) * frame.rowPitch +
				static_cast<std::size_t>(x - frame.originX) * 3;
		}

		double Mean(const RgbFrame& frame, const Region& region, Channel channel)
		{
			double sum = 0;
			for (int y = region.y; y < region.y + region.height; ++y)
			{
				auto pixel = PixelAt(frame, region.x, y);
				for (int x = 0; x < region.width; ++x, pixel += 3)
				{
					if (channel == Channel::Luma)
						sum += .299 * pixel[0] + .587 * pixel[1] + .114 * pixel[2];
					else
						sum += pixel[2] - pixel[0];
				}
			}
			return sum / (region.width * region.height);
		}

		double HoleScore(const RgbFrame& frame, Point point)
		{
			double best = std::numeric_limits<double>::lowest();
			for (int shift = -3; shift <= 3; ++shift)
			{
				const int x = point.x;
				const int y = point.y + shift;
				const double center = Mean(frame, {x - 3, y - 1, 7, 3}, Channel::Luma);
				const double upperRim = Mean(frame, {x - 3, y - 7, 7, 2}, Channel::Luma);
				const double before = Mean(frame, {x - 13, y - 7, 5, 4}, Channel::Luma);
				const double after = Mean(frame, {x + 8, y + 3, 5, 4}, Channel::Luma);
				const double contrast = std::min(upperRim, (before + after) / 2) - center;
				best = std::max(best, contrast - std::abs(shift) * 4);
			}
			return std::min(MaxHoleScore, best);
		}

		struct PlateReading
		{
			Position position;
			double score;
			double gap;
		};

		bool Matches(const PlateReading& plate)
		{
			return plate.score >= MinGeometryScore && plate.gap >= MinScoreGap;
		}

		PlateReading ReadPlate(const RgbFrame& frame, const PlateTrack& track)
		{
			// At offset zero the pin covers its hole. The six empty holes identify
			// which of the seven positions the plate occupies relative to the pin.
			constexpr int Extent = Limit * 2;
			std::array<double, Extent * 2 + 1> holes{};
			for (int offset = -Extent; offset <= Extent; ++offset)
			{
				if (offset != 0)
					holes[static_cast<std::size_t>(offset + Extent)] = HoleScore(frame, Project(track, offset));
			}

			PlateReading best{0, std::numeric_limits<double>::lowest(), 0};
			double runnerUp = best.score;
			for (int position = -Limit; position <= Limit; ++position)
			{
				double weakest = MaxHoleScore;
				double sum = 0;
				double outside = 0;
				for (int offset = -Extent; offset <= Extent; ++offset)
				{
					if (offset == 0)
						continue;
					const auto hole = holes[static_cast<std::size_t>(offset + Extent)];
					const auto distance = std::abs(offset + position);
					if (distance <= Limit)
					{
						weakest = std::min(weakest, hole);
						sum += hole;
					}
					else if (distance == Limit + 1)
						outside = std::max(outside, hole);
				}
				const double score = weakest * 2 + sum / Extent - outside * 1.2;
				if (score > best.score)
				{
					runnerUp = best.score;
					best = {static_cast<Position>(position), score, 0};
				}
				else
				{
					runnerUp = std::max(runnerUp, score);
				}
			}
			best.gap = best.score - runnerUp;
			return best;
		}

		std::optional<std::size_t> FindSelected(const RgbFrame& frame, std::span<const PlateTrack> tracks, const State& positions)
		{
			std::array<double, MaxPlates> storage{};
			const auto colors = std::span(storage).first(tracks.size());
			for (std::size_t plate = 0; plate < tracks.size(); ++plate)
			{
				std::array<double, Limit * 2> samples{};
				for (std::size_t sample = 0; sample < samples.size(); ++sample)
				{
					const auto point = Project(tracks[plate], static_cast<double>(sample) + .5 - Limit - positions[plate]);
					samples[sample] = Mean(frame, {point.x - 1, point.y - 3, 3, 3}, Channel::BlueMinusRed);
				}
				std::ranges::sort(samples);
				colors[plate] = (samples[2] + samples[3]) / 2;
			}
			const auto best = std::ranges::max_element(colors);
			double next = std::numeric_limits<double>::lowest();
			for (auto it = colors.begin(); it != colors.end(); ++it)
			{
				if (it != best)
					next = std::max(next, *it);
			}
			if (*best > 1 && *best - next > 8)
				return static_cast<std::size_t>(best - colors.begin());
			return std::nullopt;
		}

		Reading ReadLayout(const RgbFrame& frame, std::span<const PlateTrack> tracks, bool* outerMatch = nullptr)
		{
			State positions;
			positions.reserve(tracks.size());
			std::size_t matched = 0;
			double confidence = 1;
			for (const auto& track : tracks)
			{
				const auto plate = ReadPlate(frame, track);
				if (Matches(plate))
				{
					++matched;
					if (outerMatch && (&track == &tracks.front() || &track == &tracks.back()))
						*outerMatch = true;
				}
				confidence = std::min(confidence, std::clamp(plate.score / (3 * MaxHoleScore), 0.0, 1.0));
				positions.push_back(plate.position);
			}
			if (matched < 4)
				return {Status::NoMatch, {}, confidence, {}, {}};
			if (matched != tracks.size())
				return {Status::Ambiguous, PlateRegion, confidence, {}, {}};
			const auto selected = FindSelected(frame, tracks, positions);
			return {Status::Recognized, PlateRegion, confidence, std::move(positions), selected};
		}

		Reading ReadFamily(const RgbFrame& frame, std::span<const PlateTrack> outer, std::span<const PlateTrack> inner,
			bool requireSelection = false)
		{
			bool outerMatch = false;
			auto wide = ReadLayout(frame, outer, &outerMatch);
			if (wide.status == Status::Recognized)
				return wide;
			auto narrow = ReadLayout(frame, inner);
			if (narrow.status != Status::Recognized)
				return wide;
			// The inner four rows can briefly match while a six-plate lock animates.
			if (outerMatch || (requireSelection && !narrow.selected))
				return {Status::Ambiguous, PlateRegion, narrow.confidence, {}, {}};
			return narrow;
		}

		std::optional<PickCounter> ReadPickCounter(const RgbFrame& frame)
		{
			// The counter uses a fixed peach badge and dark digits below the pick icon.
			int background = 0;
			for (const int y : {810, 833})
			{
				for (const int x : {1558, 1581})
				{
					const auto* pixel = PixelAt(frame, x, y);
					if (pixel[0] < 120 || pixel[0] - pixel[1] < 10 || pixel[1] - pixel[2] < 4)
						return {};
					background += pixel[1];
				}
			}
			const int threshold = background / 8;
			PickCounter result{};
			int ink = 0;
			for (std::size_t y = 0; y < result.size(); ++y)
			{
				for (int x = 0; x < 22; ++x)
					if (PixelAt(frame, 1559 + x, 812 + static_cast<int>(y))[1] < threshold)
						result[y] |= 1u << x;
				ink += std::popcount(result[y]);
			}
			if (ink < 12 || ink > 220)
				return {};
			return result;
		}
	}

	Point PinCenter(std::size_t plateCount, std::size_t plate)
	{
		if (plateCount == FourTracks.size() && plate < plateCount)
			return Project(FourTracks[plate], 0);
		if (plateCount == SevenTracks.size() && plate < plateCount)
			return Project(SevenTracks[plate], 0);
		if (plateCount == FiveTracks.size() && plate < plateCount)
			return Project(FiveTracks[plate], 0);
		if (plateCount == SixTracks.size() && plate < plateCount)
			return Project(SixTracks[plate], 0);
		return {};
	}

	bool PickCounterChanged(const PickCounter& before, const PickCounter& after)
	{
		int difference = 0;
		for (std::size_t i = 0; i < before.size(); ++i)
			difference += std::popcount(before[i] ^ after[i]);
		return difference >= 8;
	}

	static Reading ReadGeometry(const RgbFrame& frame)
	{
		auto even = ReadFamily(frame, SixTracks, FourTracks, true);
		auto odd = ReadFamily(frame, SevenTracks, FiveTracks);
		if (even.status == Status::Recognized && odd.status == Status::Recognized)
			return {Status::Ambiguous, PlateRegion, std::max(even.confidence, odd.confidence), {}, {}};
		if (odd.status == Status::Recognized || (even.status == Status::NoMatch && odd.status == Status::Ambiguous))
			return odd;
		return even;
	}

	static bool SupportsFrame(const RgbFrame& frame)
	{
		const bool full = frame.originX == 0 && frame.originY == 0 &&
			frame.width == CalibratedWidth && frame.height == CalibratedHeight;
		const bool cropped = frame.originX == RecognitionRegion.x && frame.originY == RecognitionRegion.y &&
			frame.width == RecognitionRegion.width && frame.height == RecognitionRegion.height;
		return (full || cropped) && frame.rowPitch >= frame.width * 3 &&
			frame.rowPitch <= frame.pixels.size() / frame.height;
	}

	State ReadFourPlateCandidate(const RgbFrame& frame)
	{
		if (!SupportsFrame(frame))
			return {};
		auto reading = ReadFamily(frame, SixTracks, FourTracks);
		if (reading.status != Status::Recognized || reading.positions.size() != FourTracks.size())
			return {};
		return std::move(reading.positions);
	}

	// Require the dim gray body and shackle of every padlock. A dark or
	// missing HUD alone is not evidence that the indicator reads zero.
	static bool AllDifficultyIconsDim(const RgbFrame& frame)
	{
		for (const int x : {1615, 1638, 1661, 1684})
		{
			const auto dim = [&](int dx, int y)
			{
				const auto* rgb = PixelAt(frame, x + dx, y);
				return rgb[0] >= 45 && rgb[0] <= 85 &&
					std::abs(rgb[0] - rgb[1]) <= 12 && std::abs(rgb[0] - rgb[2]) <= 12;
			};
			if (!dim(0, 185) || !dim(-3, 188) || !dim(3, 188) ||
				!dim(-3, 194) || !dim(3, 194) || !dim(0, 191) ||
				PixelAt(frame, x, 189)[0] + 15 > PixelAt(frame, x, 191)[0])
				return false;
		}
		return true;
	}

	Reading ReadLock(const RgbFrame& frame)
	{
		if (!SupportsFrame(frame))
			return {Status::UnsupportedFrame, {}, 0, {}, {}};
		auto reading = ReadGeometry(frame);
		reading.pickCounter = ReadPickCounter(frame);
		reading.allIconsDim = reading.status == Status::Recognized && AllDifficultyIconsDim(frame);
		return reading;
	}
}
