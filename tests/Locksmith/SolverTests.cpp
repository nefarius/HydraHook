#include "../../samples/HydraHook-Locksmith/solver/PuzzleSolver.h"

#include <array>
#include <cstdlib>
#include <iostream>

namespace
{
	using namespace locksmith;

	void Check(bool passed, const char* description)
	{
		if (!passed)
		{
			std::cerr << description << '\n';
			std::exit(1);
		}
	}

	void TestMoveEffects()
	{
		const Topology topology{
			{{-2, 2}, {-2, 2}, {-2, 2}},
			{0, 0, 0},
			{{{-1, -1, 0}}, {{0, 1, -1}}, {{1, 0, 1}}, {{0, 0, -1}}}
		};
		Check(ApplyMove(topology, {0, 0, 0}, 0) == State{-1, -1, 0},
			"only the explicitly listed plates move even when their effects form a cycle");
		Check(ApplyMove(topology, {0, 0, 0}, 1) == State{0, 1, -1},
			"linked plates can move in opposite directions");
		Check(ApplyMove(topology, {1, 1, 1}, 3) == State{1, 1, 0},
			"an independent plate moves by itself");
		Check(!ApplyMove(topology, {0, -2, 0}, 0), "linked boundary rejects the whole move");
		Check(!ApplyMove(topology, {-2, 0, 0}, 0), "selected boundary rejects the move");
		Check(!ApplyMove(topology, {0, 0, 0}, 4), "out-of-range action is invalid");

		const Topology fullRange{{{-128, 127}}, {0}, {{{1}}, {{-1}}}};
		Check(!ApplyMove(fullRange, {127}, 0) && !ApplyMove(fullRange, {-128}, 1),
			"position math rejects overflow before narrowing");
	}

	void TestShortestSolutionAndReplay()
	{
		const Topology topology{{{0, 2}, {0, 2}}, {2, 1}, {{{1, 0}}, {{0, 1}}, {{-1, 0}}}};
		const State initial{0, 0};
		const auto result = Solve(topology, initial);
		Check(result.status == SolveStatus::Solved, "reachable goal is solved");
		Check(result.moves == std::vector<ActionId>{0, 0, 1}, "BFS chooses a deterministic shortest path");
		Check(Solve(topology, initial).moves == result.moves, "repeated searches return the same moves");
		Check(VerifySolution(topology, initial, result.moves), "solution reaches the goal on replay");
		Check(!VerifySolution(topology, {1, 0}, result.moves), "solution is checked against the supplied initial state");
		Check(!VerifySolution(topology, initial, std::array<ActionId, 1>{0}), "partial path does not reach the goal");
		Check(!VerifySolution(topology, initial, std::array<ActionId, 1>{3}), "replay rejects an unknown action");
		const auto solved = Solve(topology, topology.goal);
		Check(solved.status == SolveStatus::Solved && solved.moves.empty() && solved.visited == 1,
			"the initial goal requires zero moves");
	}

	void TestLimitsAndValidation()
	{
		const Topology topology{{{0, 2}}, {1}, {{{2}}, {{-2}}}};
		const auto exhausted = Solve(topology, {0});
		Check(exhausted.status == SolveStatus::Unsolvable && exhausted.visited == 2,
			"cycles visit each equal state only once before reporting unsolvable");
		SearchLimits limits;
		limits.maxVisited = 1;
		const auto bounded = Solve(topology, {0}, limits);
		Check(bounded.status == SolveStatus::BudgetExceeded && bounded.visited == 1,
			"visited cap includes the root and is distinct from unsolvable");
		limits.timeBudget = std::chrono::milliseconds(0);
		Check(Solve(topology, {0}, limits).status == SolveStatus::BudgetExceeded,
			"zero time budget prevents search");
		std::stop_source stop;
		stop.request_stop();
		limits.stop = stop.get_token();
		Check(Solve(topology, {0}, limits).status == SolveStatus::Cancelled,
			"cancellation is distinct from budget exhaustion");

		Check(Solve(topology, {}).status == SolveStatus::InvalidPuzzle, "missing state is invalid");
		Check(Solve(topology, {3}).status == SolveStatus::InvalidPuzzle, "out-of-range initial state is invalid");
		Check(Solve({{{0, 1}}, {2}, {}}, {0}).status == SolveStatus::InvalidPuzzle, "invalid goal");
		Check(Solve({{{0, 1}}, {1}, {{{}}}}, {0}).status == SolveStatus::InvalidPuzzle, "invalid offsets");
		Check(Solve({{{0, 1}}, {1}, {{{0}}}}, {0}).status == SolveStatus::InvalidPuzzle, "zero-effect action");
		Check(Solve({{{0, 1}}, {1}, {}}, {0}).status == SolveStatus::Unsolvable,
			"valid puzzle with no actions can be unsolvable");
	}
}

int main()
{
	TestMoveEffects();
	TestShortestSolutionAndReplay();
	TestLimitsAndValidation();
	std::cout << "Locksmith solver tests passed\n";
}
