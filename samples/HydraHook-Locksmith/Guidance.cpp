#include "Guidance.h"

#include <algorithm>
#include <cstdlib>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace locksmith
{
	// Moving toward the chosen first plate reduces that route's cost by the
	// full distance traveled. No other route can improve by more than that.
	static bool OnRoute(std::size_t from, std::size_t current, std::size_t target)
	{
		return current >= std::min(from, target) && current <= std::max(from, target);
	}

	Guidance::Guidance(Puzzle profile) : profile_(std::move(profile))
	{
		if (profile_.initial.size() != 6 || profile_.topology.actions.size() != 12 || profile_.actionNames.size() != 12)
			throw std::runtime_error("Locksmith expects a six-plate profile with 12 measured moves");

		actionPlates_.resize(profile_.actionNames.size());
		for (std::size_t plate = 0; plate < profile_.initial.size(); ++plate)
		{
			const auto label = "p" + std::to_string(plate + 1);
			for (const auto suffix : {"-plus", "-minus"})
			{
				const auto it = std::ranges::find(profile_.actionNames, label + suffix);
				if (it == profile_.actionNames.end())
					throw std::runtime_error("Locksmith profile has missing movement labels");
				actionPlates_[it - profile_.actionNames.begin()] = plate;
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

	std::optional<State> Guidance::ExpectedMove(const State& positions) const
	{
		return moves_.empty() ? std::nullopt : ApplyMove(profile_.topology, positions, moves_.front());
	}

	std::optional<Hint> Guidance::Observe(const vision::Reading& reading, std::stop_token stop, bool replacingPick)
	{
		if (reading.status != vision::Status::Recognized)
		{
			previous_.clear();
			if (reading.status == vision::Status::NoMatch && !replacingPick && ++missing_ >= 4)
				Reset();
			return {};
		}

		missing_ = 0;
		if (reading.positions.size() != profile_.initial.size() || reading.positions == profile_.topology.goal)
		{
			Reset();
			return {};
		}
		if (!reading.selected || *reading.selected >= reading.positions.size())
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

		if (reading.positions != solvedFrom_ ||
			(!moves_.empty() && !OnRoute(solvedSelection_, *reading.selected, actionPlates_[moves_.front()])))
		{
			SearchLimits limits;
			limits.stop = stop;
			auto result = Solve(profile_.topology, reading.positions, limits, Navigation{*reading.selected, actionPlates_});
			moves_.clear();
			if (result.status == SolveStatus::Solved &&
				VerifySolution(profile_.topology, reading.positions, result.moves))
				moves_ = std::move(result.moves);
			solvedFrom_ = reading.positions;
			solvedSelection_ = *reading.selected;
		}

		if (moves_.empty())
			return {};
		const auto& action = profile_.actionNames[moves_.front()];
		return Hint{actionPlates_[moves_.front()], *reading.selected,
			action.ends_with("-plus") ? 'A' : 'D', moves_.size()};
	}

	void Learner::Reset()
	{
		if (std::ranges::any_of(model_.actions, [](const auto& action) { return action.has_value(); }))
			saved_ = std::move(model_);
		auto saved = std::move(saved_);
		*this = Learner{};
		saved_ = std::move(saved);
	}

	bool Learner::Resume(std::size_t plateCount)
	{
		if (model_.plateCount != plateCount || !saved_ || saved_->plateCount != plateCount)
			return false;
		auto saved = std::move(*saved_);
		*this = Learner{};
		model_ = std::move(saved);
		return true;
	}

	void Learner::Key(char key, Time time)
	{
		if (key == '\x1b')
		{
			Reset();
			return;
		}
		// A lock reset can return to identical pins. Let the player retry
		// inconclusive taps without forgetting confirmed breaks or effects.
		if (key == 'R' && canRetryProbes_)
		{
			for (auto& states : model_.unchanged)
				states.clear();
			plannedFrom_.clear();
			canRetryProbes_ = false;
		}
		if ((key == 'A' || key == 'D') && stable_ && !probe_)
			probe_ = Probe{*stable_, stable_->selected * 2 + (key == 'D'), time};
		else
			probe_.reset();
		stable_.reset();
		previous_.reset();
	}

	void Learner::PickBroke(const PickBreak& move)
	{
		probe_.reset();
		previous_.reset();
		stable_.reset();
		const auto id = move.plate * 2 + (move.key == 'D');
		if (move.plate < model_.plateCount && move.positions.size() == model_.plateCount && !model_.actions[id])
		{
			model_.blocked[id].insert(move.positions);
			model_.unchanged[id].erase(move.positions);
			++model_.breaks[id];
			plannedFrom_.clear();
		}
	}

	void Learner::ObserveEffect(const Sample& after, Time time)
	{
		using namespace std::chrono_literals;
		if (!probe_ || time <= probe_->pressed)
			return;
		if (after.selected != probe_->before.selected || time - probe_->pressed > 2s)
		{
			probe_.reset();
			return;
		}
		const auto id = probe_->action;
		if (after.positions == probe_->before.positions)
		{
			if (time - probe_->pressed < 650ms)
				return;
			if (!model_.actions[id])
			{
				model_.unchanged[id].insert(after.positions);
				plannedFrom_.clear();
			}
		}
		else
		{
			State offsets;
			for (std::size_t plate = 0; plate < after.positions.size(); ++plate)
				offsets.push_back(static_cast<Position>(after.positions[plate] - probe_->before.positions[plate]));
			const auto singleTap = std::ranges::all_of(offsets, [](Position offset) { return offset >= -1 && offset <= 1; });
			if (singleTap && offsets[after.selected] == (id % 2 ? -1 : 1))
			{
				if (!model_.actions[id])
					model_.actions[id] = Action{std::move(offsets)};
				else if (model_.actions[id]->offsets != offsets)
					model_.actions[id].reset();
				model_.blocked[id].clear();
				model_.unchanged[id].clear();
				model_.breaks[id] = 0;
				plannedFrom_.clear();
			}
		}
		probe_.reset();
	}

	void Learner::Plan(const State& state, std::size_t selected, std::stop_token stop)
	{
		plannedFrom_ = state;
		plannedSelection_ = selected;
		canRetryProbes_ = false;
		next_.reset();
		remaining_ = 0;
		searchFailure_.reset();
		failedModel_.clear();
		Topology topology{std::vector<PositionRange>(state.size(), {-3, 3}), State(state.size(), 0), {}};
		std::vector<ActionId> known;
		std::vector<std::size_t> plates;
		const auto actionCount = state.size() * 2;
		for (ActionId id = 0; id < actionCount; ++id)
		{
			if (model_.actions[id])
			{
				topology.actions.push_back(*model_.actions[id]);
				known.push_back(id);
				plates.push_back(id / 2);
			}
		}
		SearchLimits limits{.stop = stop};
		if (state.size() == 7 && known.size() == actionCount)
			limits.maxVisited = SevenPlateStateCount;
		const auto result = Solve(topology, state, limits, Navigation{selected, plates});
		if (result.status == SolveStatus::Solved && !result.moves.empty() && VerifySolution(topology, state, result.moves))
		{
			next_ = known[result.moves.front()];
			remaining_ = result.moves.size();
			return;
		}
		if (known.size() == actionCount)
		{
			searchFailure_ = result.status == SolveStatus::Solved ? SolveStatus::InvalidPuzzle : result.status;
			if (!stop.stop_requested())
			{
				std::ostringstream model;
				model << "visited=" << result.visited << " state:";
				for (const auto position : state)
					model << ' ' << static_cast<int>(position);
				for (ActionId action = 0; action < topology.actions.size(); ++action)
				{
					model << " | " << action / 2 + 1 << (action % 2 ? 'D' : 'A') << ':';
					for (const auto offset : topology.actions[action].offsets)
						model << ' ' << static_cast<int>(offset);
				}
				failedModel_ = model.str();
			}
			return;
		}

		// Breadth-first order breaks ties between equally risky probes.
		struct PositionToProbe
		{
			State state;
			std::optional<ActionId> first;
		};
		std::set<State> seen{state};
		std::vector<PositionToProbe> frontier{{state, {}}};
		const bool recovering = std::ranges::any_of(model_.breaks, [](unsigned count) { return count != 0; });
		std::optional<std::tuple<bool, int, unsigned, int>> retryRisk;
		bool sawUnchanged = false;
		for (std::size_t i = 0; i < frontier.size() && !stop.stop_requested(); ++i)
		{
			const auto current = frontier[i];
			const int limitsReached = static_cast<int>(std::ranges::count_if(current.state,
				[](Position pin) { return std::abs(pin) == 3; }));
			for (ActionId action = 0; action < actionCount; ++action)
			{
				const int dest = current.state[action / 2] + (action % 2 ? -1 : 1);
				if (!model_.actions[action] && dest >= -3 && dest <= 3 && !model_.blocked[action].contains(current.state))
				{
					if (model_.unchanged[action].contains(current.state))
					{
						sawUnchanged = true;
						continue;
					}
					const auto breaks = model_.breaks[action];
					// The selected pin is already checked. Any other pin at a limit
					// could reject the tap through an as-yet unknown link.
					const int exposed = recovering ? limitsReached - (std::abs(current.state[action / 2]) == 3) : 0;
					if (breaks == 0 && exposed == 0)
					{
						next_ = current.first.value_or(action);
						return;
					}
					// Keep the shortest route for untried probes with equal exposure.
					const int distance = breaks == 0 ? 0 : std::accumulate(current.state.begin(), current.state.end(), 0,
						[](int total, Position pin) { return total + std::abs(pin); });
					const auto risk = std::tuple{breaks != 0, exposed, breaks, distance};
					if (!retryRisk || risk < *retryRisk)
					{
						next_ = current.first.value_or(action);
						retryRisk = risk;
					}
				}
			}
			for (ActionId iAction = 0; iAction < known.size() && frontier.size() < 4096; ++iAction)
			{
				auto adjacent = ApplyMove(topology, current.state, iAction);
				if (adjacent && seen.insert(*adjacent).second)
					frontier.push_back({std::move(*adjacent), current.first.value_or(known[iAction])});
			}
		}
		canRetryProbes_ = !next_ && sawUnchanged && !stop.stop_requested();
	}

	std::optional<LearningView> Learner::Observe(const vision::Reading& reading, Time time, std::stop_token stop, bool replacingPick)
	{
		if (reading.status == vision::Status::NoMatch && !replacingPick && ++missing_ >= 4)
			Reset();
		const auto plateCount = reading.positions.size();
		if (reading.status != vision::Status::Recognized || !reading.selected || *reading.selected >= plateCount ||
			plateCount < vision::MinPlates || plateCount > vision::MaxPlates ||
			!std::ranges::all_of(reading.positions, [](Position p) { return p >= -3 && p <= 3; }))
		{
			previous_.reset();
			stable_.reset();
			return {};
		}
		if (plateCount != model_.plateCount)
			Reset();
		model_.plateCount = plateCount;
		missing_ = 0;
		if (std::ranges::all_of(reading.positions, [](Position p) { return p == 0; }))
		{
			if (replacingPick)
			{
				previous_.reset();
				stable_.reset();
			}
			else
				Reset();
			return {};
		}
		const Sample sample{reading.positions, *reading.selected};
		if (previous_ != sample)
		{
			previous_ = sample;
			stable_.reset();
			return {};
		}
		ObserveEffect(sample, time);
		LearningView view{.plateCount = plateCount, .learned = static_cast<std::size_t>(std::ranges::count_if(model_.actions,
			[](const auto& action) { return action.has_value(); })), .settling = probe_.has_value()};
		if (!probe_)
		{
			stable_ = sample;
			if (plannedFrom_ != sample.positions ||
				(remaining_ && next_ && !OnRoute(plannedSelection_, sample.selected, *next_ / 2)))
				Plan(sample.positions, sample.selected, stop);
			view.searchFailure = searchFailure_;
			view.canRetryProbes = canRetryProbes_;
			view.failedModel = failedModel_;
			if (next_)
			{
				view.hint = Hint{*next_ / 2, sample.selected, *next_ % 2 ? 'D' : 'A', remaining_};
				if (const auto& action = model_.actions[*next_])
				{
					const Topology move{std::vector<PositionRange>(plateCount, {-3, 3}), State(plateCount, 0), {*action}};
					view.expectedMove = ApplyMove(move, sample.positions, 0);
				}
			}
		}
		return view;
	}

	void AutoRun::Start(std::size_t confirmedDimPlates)
	{
		*this = AutoRun{};
		confirmedDimPlates_ = confirmedDimPlates;
		active_ = true;
	}

	void AutoRun::Expire(Time now)
	{
		using namespace std::chrono_literals;
		if (pending_ && now - pending_->sent > (replacingPick_ ? 6s : 1800ms))
			Stop();
	}

	std::optional<PickBreak> AutoRun::ObservePick(const vision::Reading& reading, Time captured)
	{
		if (!active_ || !pending_ || captured <= pending_->sent || !pending_->counter || !reading.pickCounter ||
			(pending_->key != 'A' && pending_->key != 'D') || breakConfirmed_)
			return {};
		if (reading.status != vision::Status::Recognized || !reading.selected)
			replacingPick_ = true;
		if (!vision::PickCounterChanged(*pending_->counter, *reading.pickCounter))
		{
			replacementCounter_.reset();
			return {};
		}
		replacingPick_ = true;
		if (!replacementCounter_ || vision::PickCounterChanged(*replacementCounter_, *reading.pickCounter))
		{
			replacementCounter_ = reading.pickCounter;
			return {};
		}
		breakConfirmed_ = true;
		lastBreak_ = PickBreak{pending_->before, pending_->selected, pending_->key};
		if (++breaks_ >= 3)
		{
			// Stop input immediately, but allow the last replacement animation to finish.
			recoveryUntil_ = captured + std::chrono::seconds(6);
			Stop();
		}
		return lastBreak_;
	}

	std::optional<char> AutoRun::Step(const vision::Reading& reading, const std::optional<LearningView>& view,
		Time captured, Time now, bool canSend)
	{
		using namespace std::chrono_literals;
		if (reading.allIconsDim && confirmedDimPlates_ != reading.positions.size())
		{
			Stop();
			return {};
		}
		Expire(now);
		if (!active_ || now - captured > 500ms)
			return {};
		if (pending_ && captured <= pending_->sent)
			return {};
		const bool stable = reading.status == vision::Status::Recognized && reading.selected &&
			previousSelected_ == reading.selected && previousPositions_ == reading.positions;
		const bool missing = reading.status == vision::Status::NoMatch;
		// Gothic can close the lock between captures as soon as the final pin centers.
		if (pending_ && pending_->expected && captured > pending_->sent &&
			std::ranges::all_of(*pending_->expected, [](Position position) { return position == 0; }) &&
			((missing && lockMissing_) || (reading.status == vision::Status::Recognized &&
				reading.positions == *pending_->expected && previousPositions_ == reading.positions)))
		{
			Stop();
			return {};
		}
		lockMissing_ = missing;
		previousSelected_ = reading.selected;
		previousPositions_ = reading.positions;
		if (!view && !pending_)
			Stop();
		if (!view || view->settling || !reading.selected || (pending_ && !stable))
			return {};

		if (pending_)
		{
			const auto& p = *pending_;
			if (breakConfirmed_)
			{
				if (reading.positions.size() != p.before.size() || !reading.pickCounter ||
					vision::PickCounterChanged(*replacementCounter_, *reading.pickCounter))
					return {};
			}
			else
			{
				if (replacementCounter_)
					return {};
				const bool unchanged = reading.positions == p.before && *reading.selected == p.selected;
				if (unchanged && (p.expected || captured - p.sent < 650ms ||
					(view->hint && view->hint->plate == p.selected && view->hint->key == p.key)))
					return {};

				const auto wantedPlate = p.key == 'W' ? p.selected - 1 : p.key == 'S' ? p.selected + 1 : p.selected;
				bool confirmed = *reading.selected == wantedPlate && reading.positions.size() == p.before.size();
				if (confirmed && p.expected)
					confirmed = reading.positions == *p.expected;
				else if (confirmed && !unchanged)
				{
					for (std::size_t i = 0; i < p.before.size(); ++i)
					{
						const int delta = reading.positions[i] - p.before[i];
						confirmed &= i == p.selected ? delta == (p.key == 'A' ? 1 : -1) : delta >= -1 && delta <= 1;
					}
				}
				if (!confirmed)
				{
					if (replacingPick_)
						return {};
					Stop();
					return {};
				}
			}
			pending_.reset();
			replacementCounter_.reset();
			replacingPick_ = false;
			breakConfirmed_ = false;
		}
		if (!view->hint)
		{
			Stop();
			return {};
		}
		if (!canSend)
			return {};
		const auto& hint = *view->hint;
		if (hint.plate >= reading.positions.size() || *reading.selected >= reading.positions.size() ||
			(hint.key != 'A' && hint.key != 'D'))
		{
			Stop();
			return {};
		}
		char key = hint.key;
		auto expected = view->expectedMove;
		const bool selecting = hint.plate != *reading.selected;
		// A route can cross the whole lock between moves. Bound navigation
		// separately so confirmed W/S taps do not exhaust the A/D budget.
		if (moveInputs_ >= 160 || (selecting && selectionInputs_ >= reading.positions.size() - 1))
		{
			inputLimitReached_ = true;
			Stop();
			return {};
		}
		if (selecting)
		{
			key = hint.plate < *reading.selected ? 'W' : 'S';
			expected = reading.positions;
		}
		if (lastBreak_ && lastBreak_->plate == *reading.selected && lastBreak_->key == key &&
			lastBreak_->positions == reading.positions)
		{
			Stop();
			return {};
		}
		pending_ = Pending{reading.positions, std::move(expected), *reading.selected, key, now, reading.pickCounter};
		previousSelected_.reset();
		lockMissing_ = false;
		if (selecting)
			++selectionInputs_;
		else
		{
			++moveInputs_;
			selectionInputs_ = 0;
		}
		return key;
	}
}
