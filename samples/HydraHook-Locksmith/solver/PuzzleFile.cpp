#include "PuzzleFile.h"

#include <charconv>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace locksmith
{
	namespace
	{
		State ReadPositions(std::istringstream& line)
		{
			State positions;
			for (std::string token; line >> token;)
			{
				int value = 0;
				const auto begin = token.data() + (token.front() == '+');
				const auto end = token.data() + token.size();
				const auto [next, error] = std::from_chars(begin, end, value);
				if ((token.front() == '+' && (begin == end || *begin < '0' || *begin > '9')) ||
					error != std::errc{} || next != end ||
					value < std::numeric_limits<Position>::min() ||
					value > std::numeric_limits<Position>::max())
					throw std::runtime_error("expected a signed 8-bit integer, got " + token);
				positions.push_back(static_cast<Position>(value));
			}
			return positions;
		}
	}

	Puzzle ReadPuzzle(std::istream& input)
	{
		const std::vector<std::string> headers{"min", "max", "initial", "goal"};
		std::vector<State> fields;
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

}
