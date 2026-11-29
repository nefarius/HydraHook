#pragma once

#include "PuzzleSolver.h"

#include <iosfwd>
#include <string>

namespace locksmith
{
	struct Puzzle
	{
		Topology topology;
		State initial;
		std::vector<std::string> actionNames;
	};

	Puzzle ReadPuzzle(std::istream& input);
}
