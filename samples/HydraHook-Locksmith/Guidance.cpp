#include "Guidance.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace locksmith
{
	Guidance::Guidance(Puzzle profile) : profile_(std::move(profile))
	{
		if (profile_.initial.size() != 6 || profile_.topology.actions.size() != 12)
			throw std::runtime_error("Locksmith expects a six-plate profile with 12 measured moves");

		for (std::size_t plate = 0; plate < profile_.initial.size(); ++plate)
		{
			const auto label = "p" + std::to_string(plate + 1);
			for (const auto suffix : {"-plus", "-minus"})
			{
				if (std::ranges::find(profile_.actionNames, label + suffix) == profile_.actionNames.end())
					throw std::runtime_error("Locksmith profile has missing movement labels");
			}
		}
	}

	void Guidance::Reset()
	{
		armed_ = false;
		missing_ = 0;
		previous_.clear();
		solvedFrom_.clear();
		moves_.clear();
	}

	std::optional<Hint> Guidance::Observe(const vision::Reading& reading, std::stop_token stop)
	{
		if (reading.status != vision::Status::Recognized)
		{
			previous_.clear();
			if (reading.status == vision::Status::NoMatch && ++missing_ >= 4)
				Reset();
			return {};
		}

		missing_ = 0;
		if (reading.positions == profile_.topology.goal)
		{
			Reset();
			return {};
		}
		if (!reading.selected)
		{
			previous_.clear();
			return {};
		}
		if (reading.positions != previous_)
		{
			previous_ = reading.positions;
			return {};
		}
		if (!armed_)
		{
			if (reading.positions != profile_.initial)
				return {};
			armed_ = true;
		}

		if (reading.positions != solvedFrom_)
		{
			SearchLimits limits;
			limits.stop = stop;
			auto result = Solve(profile_.topology, reading.positions, limits);
			moves_.clear();
			if (result.status == SolveStatus::Solved &&
				VerifySolution(profile_.topology, reading.positions, result.moves))
				moves_ = std::move(result.moves);
			solvedFrom_ = reading.positions;
		}

		if (moves_.empty())
			return {};
		const auto& action = profile_.actionNames[moves_.front()];
		return Hint{static_cast<std::size_t>(action[1] - '1'), *reading.selected,
			action.ends_with("-plus") ? 'A' : 'D', moves_.size()};
	}
}
