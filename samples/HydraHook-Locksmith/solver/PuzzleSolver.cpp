#include "PuzzleSolver.h"

#include <algorithm>
#include <array>
#include <limits>
#include <cstdlib>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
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

		// Each base-seven digit represents a pin position. For unit effects, one
		// mask check rejects any action that crosses the end of a plate.
		SolveResult SolveCompleteSevenPlate(const Topology& topology, const State& initial, const SearchLimits& limits,
			std::chrono::steady_clock::time_point started)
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
					parent[next] = (static_cast<std::uint32_t>(current) << 4) | static_cast<std::uint32_t>(action);
					frontier.push_back(next);
					if (next == goal)
					{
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
			std::chrono::steady_clock::time_point started)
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

			while (!frontier.empty())
			{
				if (limits.stop.stop_requested())
					return {SolveStatus::Cancelled, {}, seen.size()};
				if (std::chrono::steady_clock::now() - started >= limits.timeBudget)
					return {SolveStatus::BudgetExceeded, {}, seen.size()};
				const auto candidate = frontier.top();
				frontier.pop();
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
					if (existing == seen.end())
					{
						if (seen.size() == limits.maxVisited)
							return {SolveStatus::BudgetExceeded, {}, seen.size()};
						existing = seen.emplace(std::move(*next), StatePath{distance, nodes.size()}).first;
					}
					else
					{
						if (existing->second.distance <= distance)
							continue;
						existing->second = {distance, nodes.size()};
					}
					nodes.push_back({&existing->first, candidate.node, action});
					if (existing->first == topology.goal)
					{
						// A predecessor one move from the goal has a remaining bound
						// of exactly one, so its queue priority proves this path is shortest.
						std::vector<ActionId> moves;
						for (std::size_t node = nodes.size() - 1; node != 0; node = nodes[node].parent)
							moves.push_back(nodes[node].action);
						std::ranges::reverse(moves);
						return {SolveStatus::Solved, std::move(moves), seen.size()};
					}
					const auto estimate = remaining(existing->first);
					frontier.push({distance + estimate, estimate, nodes.size() - 1});
				}
			}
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

	SolveResult Solve(const Topology& topology, const State& initial, const SearchLimits& limits)
	{
		using Clock = std::chrono::steady_clock;
		const auto started = Clock::now();
		if (limits.stop.stop_requested())
			return {SolveStatus::Cancelled, {}};
		if (!ValidTopology(topology) || !ValidState(topology, initial))
			return {SolveStatus::InvalidPuzzle, {}};
		if (limits.maxVisited == 0 || Clock::now() - started >= limits.timeBudget)
			return {SolveStatus::BudgetExceeded, {}};
		if (initial == topology.goal)
			return {SolveStatus::Solved, {}, 1};
		if (initial.size() == 7 && topology.actions.size() == 14 && limits.maxVisited >= SevenPlateStateCount &&
			std::ranges::all_of(topology.ranges, [](PositionRange range) { return range.minimum == -3 && range.maximum == 3; }) &&
			std::ranges::all_of(topology.actions, [](const Action& action) {
				return std::ranges::all_of(action.offsets, [](Position offset) { return offset >= -1 && offset <= 1; });
			}))
			return SolveCompleteSevenPlate(topology, initial, limits, started);
		if (initial.size() >= 7 && !topology.actions.empty())
			return SolveLargePuzzle(topology, initial, limits, started);

		// References to set entries survive rehash. The frontier retains only those
		// references and parent indices so each discovered state is stored once.
		std::unordered_set<State, StateHash> visited;
		auto root = visited.insert(initial).first;
		std::vector<SearchNode> frontier{{&*root, 0, 0}};

		for (std::size_t parent = 0; parent < frontier.size(); ++parent)
		{
			if (limits.stop.stop_requested())
				return {SolveStatus::Cancelled, {}, visited.size()};
			if (Clock::now() - started >= limits.timeBudget)
				return {SolveStatus::BudgetExceeded, {}, visited.size()};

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

				const auto entry = visited.insert(std::move(*next)).first;
				frontier.push_back({&*entry, parent, action});
				if (*entry == topology.goal)
				{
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
