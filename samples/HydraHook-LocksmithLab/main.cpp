#include "../HydraHook-Locksmith/solver/PuzzleFile.h"
#include "ImageFile.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
	locksmith::Puzzle LoadPuzzle(const std::filesystem::path& path)
	{
		std::ifstream input(path);
		if (!input)
			throw std::runtime_error("could not open puzzle file");
		return locksmith::ReadPuzzle(input);
	}

	int Run(const std::filesystem::path& path, const locksmith::vision::Reading* observed = nullptr,
		std::optional<locksmith::Puzzle> loaded = {})
	{
		try
		{
			auto puzzle = loaded ? std::move(*loaded) : LoadPuzzle(path);
			if (observed)
			{
				puzzle.initial = observed->positions;
				if (!observed->selected && puzzle.initial != puzzle.topology.goal)
				{
					std::cout << "Waiting for a highlighted plate\n";
					return 5;
				}
			}
			const auto started = std::chrono::steady_clock::now();
			const auto result = locksmith::Solve(puzzle.topology, puzzle.initial);
			const auto duration = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - started);
			std::cout << "Visited " << result.visited << " states in " << duration.count() << " ms\n";

			switch (result.status)
			{
			case locksmith::SolveStatus::Solved:
				if (!locksmith::VerifySolution(puzzle.topology, puzzle.initial, result.moves))
					throw std::runtime_error("solution failed replay");
				std::cout << "Verified solution (" << result.moves.size()
					<< (result.moves.size() == 1 ? " move)\n" : " moves)\n");
				for (const auto action : result.moves)
					std::cout << puzzle.actionNames[action] << '\n';
				return 0;

			case locksmith::SolveStatus::Unsolvable:
				std::cout << "Unsolvable\n";
				return 2;

			case locksmith::SolveStatus::BudgetExceeded:
				std::cout << "Search budget exceeded\n";
				return 3;

			case locksmith::SolveStatus::Cancelled:
				std::cout << "Search cancelled\n";
				return 4;

			case locksmith::SolveStatus::InvalidPuzzle:
				throw std::runtime_error("invalid position bounds, state, or action offsets");
			}
		}
		catch (const std::runtime_error& error)
		{
			std::cerr << error.what() << '\n';
		}
		return 1;
	}

	int Inspect(const std::filesystem::path& path, const std::filesystem::path& puzzlePath = {})
	{
		using locksmith::vision::Status;
		try
		{
			const auto image = locksmith::lab::ReadRgbImage(path);
			auto reading = locksmith::vision::ReadLock(image.View());
			std::optional<locksmith::Puzzle> loaded;
			if (reading.status == Status::Ambiguous && !puzzlePath.empty())
			{
				auto candidate = locksmith::vision::ReadFourPlateCandidate(image.View());
				if (!candidate.empty())
				{
					loaded = LoadPuzzle(puzzlePath);
					if (candidate == loaded->topology.goal)
					{
						reading.status = Status::Recognized;
						reading.positions = std::move(candidate);
					}
				}
			}
			std::cout << "Geometry confidence: " << reading.confidence << '\n';
			if (reading.status != Status::Recognized)
			{
				std::cout << (reading.status == Status::Ambiguous ? "Ambiguous lock geometry\n" :
					"No matching lock geometry\n");
				return 5;
			}

			std::cout << "Positions:";
			for (const auto position : reading.positions)
				std::cout << ' ' << static_cast<int>(position);
			std::cout << '\n';
			if (reading.selected)
				std::cout << "Selected plate: " << *reading.selected + 1 << '\n';
			else
				std::cout << "Selected plate: unknown\n";

			if (puzzlePath.empty())
				return 0;
			return Run(puzzlePath, &reading, std::move(loaded));
		}
		catch (const std::runtime_error& error)
		{
			std::cerr << error.what() << '\n';
			return 1;
		}
	}
}

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[])
#else
int main(int argc, char* argv[])
#endif
{
	if (argc == 3 && std::filesystem::path(argv[1]) == "--puzzle")
		return Run(argv[2]);
	if (argc >= 3 && std::filesystem::path(argv[1]) == "--image")
	{
		if (argc == 3)
			return Inspect(argv[2]);
		if (argc == 5 && std::filesystem::path(argv[3]) == "--puzzle")
			return Inspect(argv[2], argv[4]);
	}
	std::cerr << "Usage: HydraHook-LocksmithLab --puzzle <path>\n"
		"       HydraHook-LocksmithLab --image <path> [--puzzle <path>]\n";
	return 1;
}
