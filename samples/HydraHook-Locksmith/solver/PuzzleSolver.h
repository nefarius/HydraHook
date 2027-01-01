#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

namespace locksmith
{
	using Position = std::int8_t;
	using State = std::vector<Position>;
	using ActionId = std::size_t;

	struct PositionRange
	{
		Position minimum;
		Position maximum;
	};

	struct Action
	{
		// Complete signed changes for one action, in plate order.
		State offsets;
	};

	struct Topology
	{
		std::vector<PositionRange> ranges;
		State goal;
		std::vector<Action> actions;
	};

	enum class SolveStatus
	{
		Solved,
		Unsolvable,
		BudgetExceeded,
		Cancelled,
		InvalidPuzzle
	};

	// Seven plates with seven positions each.
	inline constexpr std::size_t SevenPlateStateCount = 823'543;

	struct SearchLimits
	{
		std::size_t maxVisited = 100'000;
		std::chrono::steady_clock::duration timeBudget = std::chrono::seconds(1);
		std::stop_token stop;
	};

	struct SolveResult
	{
		SolveStatus status;
		std::vector<ActionId> moves;
		std::size_t visited = 0;
	};

	// A move is atomic. If any resulting position is outside its range, it is illegal.
	std::optional<State> ApplyMove(const Topology& topology, const State& state, ActionId action);
	bool VerifySolution(const Topology& topology, const State& initial, std::span<const ActionId> moves);

	// Zero-based selected plate and target plate for each action in topology order.
	// Navigation borrows the mapping. Keep its storage valid for the lifetime
	// of each Navigation copy, including the entire synchronous Solve call.
	struct Navigation
	{
		std::size_t selected;
		std::span<const std::size_t> plates;
	};

	// Minimize actions first, then selection taps if supplied, then input order.
	// maxVisited counts distinct pin states including the initial state.
	SolveResult Solve(const Topology& topology, const State& initial, const SearchLimits& limits = {},
		std::optional<Navigation> navigation = {});
}
