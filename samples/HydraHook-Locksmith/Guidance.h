#pragma once

#include "solver/PuzzleFile.h"
#include "vision/LockInterface.h"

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

	class Guidance
	{
	public:
		explicit Guidance(Puzzle profile);
		std::optional<Hint> Observe(const vision::Reading& reading, std::stop_token stop = {});
		void Reset();

	private:
		Puzzle profile_;
		bool armed_ = false;
		unsigned missing_ = 0;
		State previous_;
		State solvedFrom_;
		std::vector<ActionId> moves_;
	};
}
