#include "PuzzleSolver.h"

#include <algorithm>
#include <array>
#include <limits>
#include <cstdlib>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace locksmith
{
	namespace
	{
		bool InRange(int position, PositionRange range)
		{
			return position >= range.minimum && position <= range.maximum;
		}

		bool ValidState(const Topology& topology, const State& state)
		{
			if (state.empty() || state.size() != topology.ranges.size())
				return false;

			for (std::size_t plate = 0; plate < state.size(); ++plate)
			{
				if (!InRange(state[plate], topology.ranges[plate]))
					return false;
			}
			return true;
		}

		bool ValidTopology(const Topology& topology)
		{
			return ValidState(topology, topology.goal) &&
				std::ranges::all_of(topology.actions, [&](const Action& action)
				{
					return action.offsets.size() == topology.ranges.size() &&
						std::ranges::any_of(action.offsets, [](Position offset) { return offset != 0; });
				});
		}

		std::optional<State> ApplyOffsets(const Topology& topology, const State& state, const Action& action)
		{
			State result(state.size());
			for (std::size_t plate = 0; plate < state.size(); ++plate)
			{
				const int position = state[plate] + action.offsets[plate];
				if (!InRange(position, topology.ranges[plate]))
					return std::nullopt;
				result[plate] = static_cast<Position>(position);
			}
			return result;
		}

		struct StateHash
		{
			std::size_t operator()(const State& state) const noexcept
			{
				std::size_t hash = 2166136261u;
				for (Position position : state)
					hash = (hash ^ static_cast<std::uint8_t>(position)) * 16777619u;
				return hash;
			}
		};

		struct SearchNode
		{
			const State* state;
			std::size_t parent;
			ActionId action;
		};

		// Walk the shortest-path graph backwards, one depth at a time. Only
		// positions on a shortest route need costs for each possible selection.
		// Subtract actual effects: an opposite key need not be the inverse.
		template<class Distance>
		SolveResult MinimizeNavigation(const Topology& topology, const State& initial, Navigation navigation,
			const SearchLimits& limits, std::chrono::steady_clock::time_point started, std::size_t visited,
			Distance distance)
		{
			struct Choice
			{
				std::size_t taps = (std::numeric_limits<std::size_t>::max)();
				ActionId action = 0;
			};
			using Choices = std::vector<Choice>;
			using Routes = std::unordered_map<State, Choices, StateHash>;
			Routes routes;
			auto goal = routes.try_emplace(topology.goal, initial.size(), Choice{0, 0}).first;
			// References to map entries remain valid across rehashes.
			std::vector<const typename Routes::value_type*> queue{&*goal};
			State before(initial.size());
			for (std::size_t i = 0; i < queue.size(); ++i)
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, visited};
				if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, visited};
				const auto& [state, suffix] = *queue[i];
				const auto depth = distance(state);
				if (depth == 0)
					break;
				for (ActionId id = 0; id < topology.actions.size(); ++id)
				{
					const auto& offsets = topology.actions[id].offsets;
					bool valid = true;
					for (std::size_t p = 0; p < state.size(); ++p)
					{
						const int value = state[p] - offsets[p];
						if (!InRange(value, topology.ranges[p]))
						{
							valid = false;
							break;
						}
						before[p] = static_cast<Position>(value);
					}
					if (!valid || distance(before) != depth - 1)
						continue;
					auto [entry, added] = routes.try_emplace(before, initial.size());
					if (added)
						queue.push_back(&*entry);
					const auto plate = navigation.plates[id];
					for (std::size_t from = 0; from < state.size(); ++from)
					{
						auto& best = entry->second[from];
						const auto taps = suffix[plate].taps + (from > plate ? from - plate : plate - from);
						if (std::tie(taps, id) < std::tie(best.taps, best.action))
							best = {taps, id};
					}
				}
			}

			std::vector<ActionId> moves;
			auto state = initial;
			auto selected = navigation.selected;
			while (state != topology.goal)
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, visited};
				if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, visited};
				const auto id = routes.at(state)[selected].action;
				moves.push_back(id);
				selected = navigation.plates[id];
				state = *ApplyOffsets(topology, state, topology.actions[id]);
			}
			return {SolveStatus::Solved, std::move(moves), visited};
		}

		// Each base-seven digit represents a pin position. For unit effects, one
		// mask check rejects any action that crosses the end of a plate.
		SolveResult SolveCompleteSevenPlate(const Topology& topology, const State& initial, const SearchLimits& limits,
			std::chrono::steady_clock::time_point started, std::optional<Navigation> navigation)
		{
			constexpr std::array weights{1, 7, 49, 343, 2401, 16807, 117649};
			const auto encode = [&](const State& state)
			{
				int code = 0;
				for (std::size_t i = 0; i < weights.size(); ++i)
					code += (state[i] + 3) * weights[i];
				return code;
			};

			struct EncodedAction
			{
				int delta = 0;
				unsigned forbidden = 0;
			};
			std::vector<EncodedAction> actions(topology.actions.size());
			for (ActionId action = 0; action < actions.size(); ++action)
			{
				for (std::size_t plate = 0; plate < weights.size(); ++plate)
				{
					const int offset = topology.actions[action].offsets[plate];
					actions[action].delta += offset * weights[plate];
					if (offset != 0)
						actions[action].forbidden |= 1u << (plate * 2 + (offset > 0));
				}
			}

			const auto start = encode(initial);
			const auto goal = encode(topology.goal);
			constexpr auto unseen = (std::numeric_limits<std::uint32_t>::max)();
			constexpr std::uint32_t actionMask = 15;
			std::vector<std::uint32_t> parent(SevenPlateStateCount, unseen);
			parent[start] = 0;
			std::vector<int> frontier;
			frontier.reserve(SevenPlateStateCount);
			frontier.push_back(start);

			for (std::size_t i = 0; i < frontier.size(); ++i)
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, frontier.size()};
				if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, frontier.size()};
				const int current = frontier[i];
				int digits = current;
				unsigned ends = 0;
				for (std::size_t plate = 0; plate < weights.size(); ++plate, digits /= 7)
				{
					const int digit = digits % 7;
					if (digit == 0 || digit == 6)
						ends |= 1u << (plate * 2 + (digit == 6));
				}
				for (ActionId action = 0; action < actions.size(); ++action)
				{
					const auto& effect = actions[action];
					if (ends & effect.forbidden)
						continue;
					const int next = current + effect.delta;
					if (parent[next] != unseen)
						continue;
					// Navigation needs all shortest predecessors, so store depth
					// in place of the single packed parent in that mode.
					parent[next] = navigation ? parent[current] + 1 :
						(static_cast<std::uint32_t>(current) << 4) | static_cast<std::uint32_t>(action);
					frontier.push_back(next);
					if (next == goal)
					{
						if (navigation)
							return MinimizeNavigation(topology, initial, *navigation, limits, started, frontier.size(),
								[&](const State& state) { return parent[encode(state)]; });
						std::vector<ActionId> moves;
						for (int node = goal; node != start; node = static_cast<int>(parent[node] >> 4))
							moves.push_back(parent[node] & actionMask);
						std::ranges::reverse(moves);
						return {SolveStatus::Solved, std::move(moves), frontier.size()};
					}
				}
			}
			return {SolveStatus::Unsolvable, {}, frontier.size()};
		}

		SolveResult SolveLargePuzzle(const Topology& topology, const State& initial, const SearchLimits& limits,
			std::chrono::steady_clock::time_point started, std::optional<Navigation> navigation)
		{
			std::vector<std::size_t> maxStep(initial.size(), 1);
			std::size_t maxTotalStep = 1;
			for (const auto& action : topology.actions)
			{
				std::size_t total = 0;
				for (std::size_t plate = 0; plate < initial.size(); ++plate)
				{
					const auto step = static_cast<std::size_t>(std::abs(action.offsets[plate]));
					maxStep[plate] = std::max(maxStep[plate], step);
					total += step;
				}
				maxTotalStep = std::max(maxTotalStep, total);
			}
			const auto remaining = [&](const State& state)
			{
				std::size_t total = 0;
				std::size_t longest = 0;
				for (std::size_t plate = 0; plate < state.size(); ++plate)
				{
					const auto distance = static_cast<std::size_t>(std::abs(state[plate] - topology.goal[plate]));
					total += distance;
					longest = std::max(longest, (distance + maxStep[plate] - 1) / maxStep[plate]);
				}
				// One action can reduce the distance by at most its largest step
				// for an individual plate or its total step across every plate.
				return std::max(longest, (total + maxTotalStep - 1) / maxTotalStep);
			};

			struct Candidate
			{
				std::size_t estimate;
				std::size_t remaining;
				std::size_t node;
			};
			const auto lowerPriority = [](const Candidate& a, const Candidate& b)
			{
				// Prefer progress toward the goal among equally short estimates.
				return std::tie(a.estimate, a.remaining, a.node) > std::tie(b.estimate, b.remaining, b.node);
			};
			struct StatePath
			{
				std::size_t distance;
				std::size_t node;
			};
			std::unordered_map<State, StatePath, StateHash> seen;
			const auto root = seen.emplace(initial, StatePath{0, 0}).first;
			std::vector<SearchNode> nodes{{&root->first, 0, 0}};
			std::priority_queue<Candidate, std::vector<Candidate>, decltype(lowerPriority)> frontier(lowerPriority);
			const auto initialEstimate = remaining(initial);
			frontier.push({initialEstimate, initialEstimate, 0});

			// With navigation, finish the entire optimal A* contour. A tie
			// through a different predecessor can improve the selection cost.
			std::optional<std::size_t> goalDepth;
			while (!frontier.empty())
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, seen.size()};
				if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, seen.size()};
				const auto candidate = frontier.top();
				frontier.pop();
				if (goalDepth && candidate.estimate > *goalDepth)
					break;
				const auto& state = *nodes[candidate.node].state;
				if (seen.find(state)->second.node != candidate.node)
					continue;

				const auto distance = candidate.estimate - candidate.remaining + 1;
				for (ActionId action = 0; action < topology.actions.size(); ++action)
				{
					if (limits.stop.stop_requested())
						return {SolveStatus::Cancelled, {}, seen.size()};
					if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
						return {SolveStatus::BudgetExceeded, {}, seen.size()};
					auto next = ApplyOffsets(topology, state, topology.actions[action]);
					if (!next)
						continue;
					auto existing = seen.find(*next);
					if (existing != seen.end() && existing->second.distance <= distance)
						continue;
					const auto estimate = remaining(*next);
					if (goalDepth && distance + estimate > *goalDepth)
						continue;
					if (existing == seen.end())
					{
						if (seen.size() == limits.maxVisited)
							return {SolveStatus::BudgetExceeded, {}, seen.size()};
						existing = seen.emplace(std::move(*next), StatePath{distance, nodes.size()}).first;
					}
					else
					{
						existing->second = {distance, nodes.size()};
					}
					nodes.push_back({&existing->first, candidate.node, action});
					if (existing->first == topology.goal)
					{
						if (navigation)
						{
							goalDepth = distance;
							continue;
						}
						// A predecessor one move from the goal has a remaining bound
						// of exactly one, so its queue priority proves this path is shortest.
						std::vector<ActionId> moves;
						for (std::size_t node = nodes.size() - 1; node != 0; node = nodes[node].parent)
							moves.push_back(nodes[node].action);
						std::ranges::reverse(moves);
						return {SolveStatus::Solved, std::move(moves), seen.size()};
					}
					frontier.push({distance + estimate, estimate, nodes.size() - 1});
				}
			}
			if (goalDepth)
				return MinimizeNavigation(topology, initial, *navigation, limits, started, seen.size(),
					[&](const State& state) {
						const auto it = seen.find(state);
						return it == seen.end() ? seen.size() : it->second.distance;
					});
			return {SolveStatus::Unsolvable, {}, seen.size()};
		}

	}

	std::optional<State> ApplyMove(const Topology& topology, const State& state, ActionId action)
	{
		if (action >= topology.actions.size() || !ValidTopology(topology) || !ValidState(topology, state))
			return std::nullopt;
		return ApplyOffsets(topology, state, topology.actions[action]);
	}

	bool VerifySolution(const Topology& topology, const State& initial, std::span<const ActionId> moves)
	{
		if (!ValidTopology(topology) || !ValidState(topology, initial))
			return false;

		State state = initial;
		for (const ActionId action : moves)
		{
			if (action >= topology.actions.size())
				return false;
			auto next = ApplyOffsets(topology, state, topology.actions[action]);
			if (!next)
				return false;
			state = std::move(*next);
		}
		return state == topology.goal;
	}

	SolveResult Solve(const Topology& topology, const State& initial, const SearchLimits& limits,
		std::optional<Navigation> navigation)
	{
		using Clock = std::chrono::steady_clock;
		const auto started = Clock::now();
		if (limits.stop.stop_requested())
			return {SolveStatus::Cancelled, {}};
		if (!ValidTopology(topology) || !ValidState(topology, initial))
			return {SolveStatus::InvalidPuzzle, {}};
		if (navigation && (navigation->selected >= initial.size() ||
			navigation->plates.size() != topology.actions.size() ||
			std::ranges::any_of(navigation->plates, [&](auto p) { return p >= initial.size(); })))
			return {SolveStatus::InvalidPuzzle, {}, 0};
		if (limits.maxVisited == 0 || Clock::now() - started >= limits.timeBudget)
			return {SolveStatus::BudgetExceeded, {}};
		if (initial == topology.goal)
			return {SolveStatus::Solved, {}, 1};
		if (initial.size() == 7 && topology.actions.size() == 14 && limits.maxVisited >= SevenPlateStateCount &&
			std::ranges::all_of(topology.ranges, [](PositionRange range) { return range.minimum == -3 && range.maximum == 3; }) &&
			std::ranges::all_of(topology.actions, [](const Action& action) {
				return std::ranges::all_of(action.offsets, [](Position offset) { return offset >= -1 && offset <= 1; });
			}))
			return SolveCompleteSevenPlate(topology, initial, limits, started, navigation);
		if (initial.size() >= 7 && !topology.actions.empty())
			return SolveLargePuzzle(topology, initial, limits, started, navigation);

		// References to map entries survive rehash. The frontier retains only those
		// references and parent indices so each discovered state is stored once.
		std::unordered_map<State, std::size_t, StateHash> visited;
		auto root = visited.emplace(initial, 0).first;
		std::vector<SearchNode> frontier{{&root->first, 0, 0}};

		for (std::size_t parent = 0; parent < frontier.size(); ++parent)
		{
			if (limits.stop.stop_requested())
				return {SolveStatus::Cancelled, {}, visited.size()};
			if (Clock::now() - started >= limits.timeBudget)
				return {SolveStatus::BudgetExceeded, {}, visited.size()};

			const auto depth = navigation ? visited.at(*frontier[parent].state) + 1 : 0;
			for (ActionId action = 0; action < topology.actions.size(); ++action)
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, visited.size()};
				if (Clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, visited.size()};

				auto next = ApplyOffsets(topology, *frontier[parent].state, topology.actions[action]);
				if (!next || visited.contains(*next))
					continue;
				if (visited.size() == limits.maxVisited)
					return {SolveStatus::BudgetExceeded, {}, visited.size()};

				const auto entry = visited.emplace(std::move(*next), depth).first;
				frontier.push_back({&entry->first, parent, action});
				if (entry->first == topology.goal)
				{
					if (navigation)
						return MinimizeNavigation(topology, initial, *navigation, limits, started, visited.size(),
							[&](const State& state) {
								const auto it = visited.find(state);
								return it == visited.end() ? visited.size() : it->second;
							});
					std::vector<ActionId> moves;
					for (std::size_t node = frontier.size() - 1; node != 0; node = frontier[node].parent)
						moves.push_back(frontier[node].action);
					std::ranges::reverse(moves);
					return {SolveStatus::Solved, std::move(moves), visited.size()};
				}
			}
		}
		return {SolveStatus::Unsolvable, {}, visited.size()};
	}
}
