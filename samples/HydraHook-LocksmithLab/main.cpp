#include "../HydraHook-Locksmith/solver/PuzzleSolver.h"
#include "ImageFile.h"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace
{
	struct Puzzle
	{
		locksmith::Topology topology;
		locksmith::State initial;
		std::vector<std::string> actionNames;
	};

	locksmith::State ReadPositions(std::istringstream& line)
	{
		locksmith::State positions;
		for (std::string token; line >> token;)
		{
			int value = 0;
			const auto end = token.data() + token.size();
			const auto [next, error] = std::from_chars(token.data(), end, value);
			if (error != std::errc{} || next != end ||
				value < std::numeric_limits<locksmith::Position>::min() ||
				value > std::numeric_limits<locksmith::Position>::max())
				throw std::runtime_error("expected a signed 8-bit integer, got " + token);
			positions.push_back(static_cast<locksmith::Position>(value));
		}
		return positions;
	}

	Puzzle ReadPuzzle(std::istream& input)
	{
		const std::vector<std::string> headers{"min", "max", "initial", "goal"};
		std::vector<locksmith::State> fields;
		std::unordered_set<std::string> names;
		Puzzle puzzle;
		std::size_t lineNumber = 0;

		for (std::string text; std::getline(input, text);)
		{
			++lineNumber;
			std::istringstream line(text.substr(0, text.find('#')));
			std::string keyword;
			if (!(line >> keyword))
				continue;

			try
			{
				if (fields.size() < headers.size())
				{
					if (keyword != headers[fields.size()])
						throw std::runtime_error("expected " + headers[fields.size()]);
					auto positions = ReadPositions(line);
					if (positions.empty() || (!fields.empty() && positions.size() != fields.front().size()))
						throw std::runtime_error("expected one position per plate");
					fields.push_back(std::move(positions));
					continue;
				}

				std::string name;
				if (keyword != "move" || !(line >> name))
					throw std::runtime_error("expected move and its name");
				if (!names.insert(name).second)
					throw std::runtime_error("duplicate move name " + name);
				auto offsets = ReadPositions(line);
				if (offsets.size() != fields.front().size())
					throw std::runtime_error("expected one offset per plate");
				puzzle.topology.actions.push_back({std::move(offsets)});
				puzzle.actionNames.push_back(std::move(name));
			}
			catch (const std::runtime_error& error)
			{
				throw std::runtime_error("line " + std::to_string(lineNumber) + " - " + error.what());
			}
		}

		if (!input.eof() || input.bad())
			throw std::runtime_error("could not read puzzle");
		if (fields.size() != headers.size())
			throw std::runtime_error("missing " + headers[fields.size()]);

		for (std::size_t plate = 0; plate < fields[0].size(); ++plate)
			puzzle.topology.ranges.push_back({fields[0][plate], fields[1][plate]});
		puzzle.initial = std::move(fields[2]);
		puzzle.topology.goal = std::move(fields[3]);
		return puzzle;
	}

	int Run(const std::filesystem::path& path, const locksmith::vision::Reading* observed = nullptr)
	{
		try
		{
			std::ifstream input(path);
			if (!input)
				throw std::runtime_error("could not open puzzle file");

			auto puzzle = ReadPuzzle(input);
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
			const auto reading = locksmith::vision::ReadSixPlateDoor(image.View());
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
			return Run(puzzlePath, &reading);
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
