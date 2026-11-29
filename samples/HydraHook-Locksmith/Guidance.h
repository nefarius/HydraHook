#pragma once

#include "solver/PuzzleFile.h"
#include "vision/LockInterface.h"

#include <array>
#include <set>

namespace locksmith
{
	struct Hint
	{
		std::size_t plate;
		std::size_t selected;
		char key;
		std::size_t remaining;

		bool operator==(const Hint&) const = default;
	};

	class Guidance
	{
	public:
		explicit Guidance(Puzzle profile);
		std::optional<Hint> Observe(const vision::Reading& reading, std::stop_token stop = {});
		void Reset();

	private:
		Puzzle profile_;
		bool armed_ = false;
		unsigned missing_ = 0;
		State previous_;
		State solvedFrom_;
		std::vector<ActionId> moves_;
	};

	struct LearningView
	{
		std::optional<Hint> hint{};
		std::size_t plateCount = vision::MaxPlates;
		std::size_t learned = 0;
		bool settling = false;

		bool operator==(const LearningView&) const = default;
	};

	class Learner
	{
	public:
		using Time = std::chrono::steady_clock::time_point;
		void Key(char key, Time time);
		std::optional<LearningView> Observe(const vision::Reading& reading, Time time, std::stop_token stop = {});
		void Reset();

	private:
		struct Sample
		{
			State positions;
			std::size_t selected;
			bool operator==(const Sample&) const = default;
		};
		struct Probe
		{
			Sample before;
			ActionId action;
			Time pressed;
		};

		void ObserveEffect(const Sample& after, Time time);
		void Plan(const State& state, std::stop_token stop);

		std::array<std::optional<Action>, vision::MaxPlates * 2> actions_;
		std::array<std::set<State>, vision::MaxPlates * 2> blocked_;
		std::optional<Sample> previous_;
		std::optional<Sample> stable_;
		std::optional<Probe> probe_;
		State plannedFrom_;
		std::optional<ActionId> next_;
		std::size_t remaining_ = 0;
		std::size_t plateCount_ = 0;
		unsigned missing_ = 0;
	};
}
