#include "LockInterface.h"

#include <algorithm>
#include <array>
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

		// Five plates are centered between the corresponding six-plate tracks.
		constexpr auto FiveTracks = [] {
			std::array<PlateTrack, 5> tracks{};
			for (std::size_t i = 0; i < tracks.size(); ++i)
			{
				const auto& a = SixTracks[i];
				const auto& b = SixTracks[i + 1];
				tracks[i] = {(a.x + b.x) / 2, (a.y + b.y) / 2, (a.stepX + b.stepX) / 2,
					(a.stepY + b.stepY) / 2, (a.curveX + b.curveX) / 2, (a.curveY + b.curveY) / 2};
			}
			return tracks;
		}();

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

		double Mean(const RgbFrame& frame, const Region& region, Channel channel)
		{
			double sum = 0;
			for (int y = region.y; y < region.y + region.height; ++y)
			{
				auto pixel = frame.pixels.data() + static_cast<std::size_t>(y) * frame.rowPitch +
					static_cast<std::size_t>(region.x) * 3;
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

		Reading ReadLayout(const RgbFrame& frame, std::span<const PlateTrack> tracks)
		{
			State positions;
			positions.reserve(tracks.size());
			std::size_t matched = 0;
			double confidence = 1;
			for (const auto& track : tracks)
			{
				const auto plate = ReadPlate(frame, track);
				if (plate.score >= MinGeometryScore && plate.gap >= MinScoreGap)
					++matched;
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
	}

	Point PinCenter(std::size_t plateCount, std::size_t plate)
	{
		if (plateCount == FiveTracks.size() && plate < plateCount)
			return Project(FiveTracks[plate], 0);
		if (plateCount == SixTracks.size() && plate < plateCount)
			return Project(SixTracks[plate], 0);
		return {};
	}

	Reading ReadLock(const RgbFrame& frame)
	{
		if (frame.width != CalibratedWidth || frame.height != CalibratedHeight || frame.rowPitch < CalibratedWidth * 3 ||
			frame.rowPitch > frame.pixels.size() / CalibratedHeight)
			return {Status::UnsupportedFrame, {}, 0, {}, {}};

		auto six = ReadLayout(frame, SixTracks);
		auto five = ReadLayout(frame, FiveTracks);
		if (six.status == Status::Recognized && five.status == Status::Recognized)
			return {Status::Ambiguous, PlateRegion, std::max(six.confidence, five.confidence), {}, {}};
		if (five.status == Status::Recognized || (six.status == Status::NoMatch && five.status == Status::Ambiguous))
			return five;
		return six;
	}
}
