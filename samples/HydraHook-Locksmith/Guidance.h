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
		std::optional<State> ExpectedMove(const State& positions) const;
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
		std::optional<State> expectedMove{};

		bool operator==(const LearningView&) const = default;
	};

	class AutoRun
	{
	public:
		using Time = std::chrono::steady_clock::time_point;
		void Start();
		void Stop() { active_ = false; }
		bool Active() const { return active_; }
		void Expire(Time now);
		std::optional<char> Step(const vision::Reading& reading, const std::optional<LearningView>& view,
			Time captured, Time now, bool canSend);

	private:
		struct Pending
		{
			State before;
			std::optional<State> expected;
			std::size_t selected;
			char key;
			Time sent;
		};
		std::optional<Pending> pending_;
		State previousPositions_;
		std::optional<std::size_t> previousSelected_;
		bool lockMissing_ = false;
		unsigned inputs_ = 0;
		bool active_ = false;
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
