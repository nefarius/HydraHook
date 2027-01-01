#pragma once

#include "solver/PuzzleFile.h"
#include "vision/LockInterface.h"

#include <array>
#include <set>
#include <string>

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

	struct PickBreak
	{
		State positions;
		std::size_t plate;
		char key;
	};

	class Guidance
	{
	public:
		explicit Guidance(Puzzle profile);
		std::optional<Hint> Observe(const vision::Reading& reading, std::stop_token stop = {}, bool replacingPick = false);
		std::optional<State> ExpectedMove(const State& positions) const;
		void Reset();

	private:
		Puzzle profile_;
		std::vector<std::size_t> actionPlates_;
		std::size_t solvedSelection_ = 0;
		bool armed_ = false;
		unsigned missing_ = 0;
		State previous_;
		State solvedFrom_;
		std::vector<ActionId> moves_;
	};

	enum class Confirmation { None, Auto, Resume };

	class AutoConfirmation
	{
	public:
		using Time = std::chrono::steady_clock::time_point;

		Confirmation Pending(Time now) const { return now < deadline_ ? pending_ : Confirmation::None; }

		// An unreadable frame cannot contradict a pending request. It also
		// cannot supply a hint, so the existing request deadline still applies.
		static bool Mismatch(const vision::Reading& reading, std::size_t confirmedDimPlates)
		{
			return reading.status == vision::Status::Recognized &&
				confirmedDimPlates != (reading.allIconsDim ? reading.positions.size() : 0);
		}

		// Called once per shortcut press, never on a held key.
		bool Press(bool dim, bool resume, Time now)
		{
			const auto action = resume ? Confirmation::Resume : Confirmation::Auto;
			if (!dim || Pending(now) == action)
			{
				pending_ = Confirmation::None;
				return true;
			}
			pending_ = action;
			deadline_ = now + std::chrono::seconds(5);
			return false;
		}

	private:
		Confirmation pending_ = Confirmation::None;
		Time deadline_{};
	};

	struct LearningView
	{
		std::optional<Hint> hint{};
		std::size_t plateCount = 0;
		std::size_t learned = 0;
		bool settling = false;
		bool canRetryProbes = false;
		bool allIconsDim = false;
		Confirmation confirmation = Confirmation::None;
		std::optional<State> expectedMove{};
		std::optional<SolveStatus> searchFailure{};
		std::string failedModel{};

		bool operator==(const LearningView&) const = default;
	};

	class AutoRun
	{
	public:
		using Time = std::chrono::steady_clock::time_point;
		void Start(std::size_t confirmedDimPlates = 0);
		void Stop() { active_ = false; }
		bool Active() const { return active_; }
		bool InputLimitReached() const { return inputLimitReached_; }
		bool ReplacingPick(Time captured) const
		{
			return (active_ && replacingPick_) || (recoveryUntil_ && captured < *recoveryUntil_);
		}
		std::optional<PickBreak> ObservePick(const vision::Reading& reading, Time captured);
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
			std::optional<vision::PickCounter> counter;
		};
		std::optional<Pending> pending_;
		std::optional<vision::PickCounter> replacementCounter_;
		std::optional<PickBreak> lastBreak_;
		std::optional<Time> recoveryUntil_;
		State previousPositions_;
		std::optional<std::size_t> previousSelected_;
		bool lockMissing_ = false;
		unsigned moveInputs_ = 0;
		std::size_t selectionInputs_ = 0;
		bool inputLimitReached_ = false;
		unsigned breaks_ = 0;
		std::size_t confirmedDimPlates_ = 0;
		bool active_ = false;
		bool replacingPick_ = false;
		bool breakConfirmed_ = false;
	};

	class Learner
	{
	public:
		using Time = std::chrono::steady_clock::time_point;
		void Key(char key, Time time);
		void PickBroke(const PickBreak& move);
		std::optional<LearningView> Observe(const vision::Reading& reading, Time time, std::stop_token stop = {}, bool replacingPick = false);
		void Reset();
		bool Resume(std::size_t plateCount);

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
		void Plan(const State& state, std::size_t selected, std::stop_token stop);

		struct Model
		{
			std::array<std::optional<Action>, vision::MaxPlates * 2> actions;
			std::array<std::set<State>, vision::MaxPlates * 2> blocked;
			std::array<std::set<State>, vision::MaxPlates * 2> unchanged;
			std::array<unsigned, vision::MaxPlates * 2> breaks{};
			std::size_t plateCount = 0;
		};
		Model model_;
		std::optional<Model> saved_;
		std::optional<Sample> previous_;
		std::optional<Sample> stable_;
		std::optional<Probe> probe_;
		State plannedFrom_;
		std::size_t plannedSelection_ = 0;
		std::optional<ActionId> next_;
		bool canRetryProbes_ = false;
		std::size_t remaining_ = 0;
		std::optional<SolveStatus> searchFailure_;
		std::string failedModel_;
		unsigned missing_ = 0;
	};
}
