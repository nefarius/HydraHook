#include "../../samples/HydraHook-Locksmith/CaptureCadence.h"
#include "../../samples/HydraHook-Locksmith/Guidance.h"
#include "../../samples/HydraHook-Locksmith/OverlayState.h"
#include "../../samples/HydraHook-Locksmith/solver/PuzzleSolver.h"
#include "../../samples/HydraHook-Locksmith/vision/LockInterface.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <sstream>
#include <stdexcept>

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

	void TestOverlayState()
	{
		using namespace std::chrono_literals;
		OverlayState display;
		const OverlayState::Time start{};
		vision::Reading lock{vision::Status::Recognized, {}, 1, {1, 0, 0, 0, 0}, 4};
		const LearningView live{.hint = Hint{1, 4, 'A', 3}, .plateCount = 5, .learned = 8};
		display.Observe(lock, {}, start, false, false);
		Check(!display.Visible(start), "no overlay before the first stable view");
		display.Observe(lock, live, start, false, false);
		const auto* panel = display.Visible(start);
		Check(panel && !panel->Waiting(live), "stable hint is visible");
		lock.selected = 3;
		display.Observe(lock, {}, start + 200ms, false, false);
		panel = display.Visible(start + 200ms);
		Check(panel && panel->Waiting({}) && panel->marker && panel->marker->plate == 1 &&
			panel->marker->left && panel->remaining == 3, "selection changes retain only dimmed progress");

		const vision::Reading ambiguous{vision::Status::Ambiguous, {}, 0, {}, {}};
		display.Observe(ambiguous, {}, start + 400ms, false, true);
		panel = display.Visible(start + 400ms);
		Check(panel && !panel->broken && panel->Waiting({}), "uncertainty alone is not a pick break");
		Check(!display.Visible(start + 800ms), "ambiguous frames cannot renew stale progress");

		display.Observe(lock, live, start + 1s, false, false);
		const LearningView settling{.plateCount = 5, .learned = 8, .settling = true};
		display.Observe(lock, settling, start + 1200ms, false, false);
		panel = display.Visible(start + 1200ms);
		Check(panel && panel->Waiting(settling) && panel->learned == 8 && panel->marker,
			"learner settling preserves the previous marker");
		vision::Reading missing{vision::Status::NoMatch, {}, 0, {}, {}, vision::PickCounter{}};
		display.Observe(missing, {}, start + 1400ms, true, true);
		panel = display.Visible(start + 1400ms);
		Check(panel && panel->broken && panel->Waiting(live) && !panel->marker,
			"confirmed break shows recovery without an obsolete arrow");
		const LearningView next{.hint = Hint{3, 3, 'D', 2}, .plateCount = 5, .learned = 9};
		display.Observe(lock, next, start + 1600ms, false, false);
		panel = display.Visible(start + 1600ms);
		Check(panel && !panel->Waiting(next) && panel->marker && panel->marker->plate == 3 &&
			!panel->marker->left && panel->remaining == 2, "fresh guidance replaces recovery");
		missing.pickCounter.reset();
		display.Observe(missing, {}, start + 1800ms, false, false);
		Check(!display.Visible(start + 1800ms), "closing the lock clears the panel immediately");

		display.Observe(lock, live, start + 2s, false, false);
		lock.positions.push_back(1);
		display.Observe(lock, {}, start + 2200ms, false, false);
		Check(!display.Visible(start + 2200ms), "a different plate count drops the marker");
		lock.positions = {1, 0, 0, 0, 0};
		display.Observe(lock, live, start + 2400ms, false, false);
		lock.positions = State(5, 0);
		display.Observe(lock, {}, start + 2600ms, false, false);
		Check(!display.Visible(start + 2600ms), "solved pins hide stale guidance");

		lock.positions[0] = 1;
		display.Observe(lock, live, start + 3s, false, false);
		display.Observe(lock, next, start + 4s, true, true);
		panel = display.Visible(start + 4s);
		Check(panel && panel->broken && !panel->marker && panel->Waiting(next),
			"a break confirmed after expiry suppresses even a fresh hint");
		display.Observe(lock, next, start + 5s, false, true);
		panel = display.Visible(start + 5s);
		Check(panel && panel->broken && !panel->marker, "recovery survives a second display timeout");
	}

	void TestCaptureCadence()
	{
		using namespace std::chrono_literals;
		CaptureCadence cadence;
		const CaptureCadence::Time start{};
		Check(cadence.Due(start), "a new capture generation probes immediately");
		cadence.Submitted(start);
		cadence.Observe(start, false);
		Check(!cadence.Due(start + 1999ms) && cadence.Due(start + 2s),
			"no lock makes the sample submit every two seconds");

		const auto found = start + 2s;
		cadence.Submitted(found);
		cadence.Observe(found, true);
		Check(!cadence.Due(found + 199ms) && cadence.Due(found + 200ms),
			"recognition brings the next capture forward to the existing tracking interval");
		for (int frame = 1; frame <= 5; ++frame)
		{
			const auto captured = found + frame * 200ms;
			Check(cadence.Due(captured), "brief recognition gaps retain the fast cadence");
			cadence.Submitted(captured);
			cadence.Observe(captured, false);
		}
		const auto missing = found + 1s;
		Check(!cadence.Due(missing + 200ms) && cadence.Due(missing + 2s),
			"a full second without a match returns to idle probing");

		const auto replaced = missing + 2s;
		cadence.Submitted(replaced);
		cadence.Observe(replaced, true);
		for (int frame = 1; frame <= 10; ++frame)
		{
			const auto captured = replaced + frame * 200ms;
			Check(cadence.Due(captured), "active auto mode preserves immediate confirmation across replacement frames");
			cadence.Submitted(captured);
			cadence.Observe(captured, true);
		}
		cadence = {};
		Check(cadence.Due(replaced + 2s + 1ms), "reset clears both the timer and lock tracking");
		cadence.Submitted(replaced + 2s + 1ms);
		Check(!cadence.Due(replaced + 2s + 201ms), "reset starts a new generation in idle mode");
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

	void TestPuzzleIntegers()
	{
		std::istringstream input("min -3 -3\nmax +3 3\ninitial +1 -1\ngoal 0 0\nmove center -1 +1\n");
		const auto puzzle = ReadPuzzle(input);
		Check(puzzle.initial == State{1, -1} && puzzle.topology.actions[0].offsets == State{-1, 1},
			"the parser accepts an optional leading plus");
		for (const auto token : {"+", "+-1", "++1", "+128", "+2x"})
		{
			std::istringstream malformed("min " + std::string(token) + "\nmax 3\ninitial 0\ngoal 0\n");
			bool rejected = false;
			try { (void)ReadPuzzle(malformed); }
			catch (const std::runtime_error&) { rejected = true; }
			Check(rejected, "malformed or out-of-range plus tokens are rejected");
		}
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

	void TestSevenPlateSearch()
	{
		Topology topology{std::vector<PositionRange>(7, {-3, 3}), State(7, 0), {}};
		for (std::size_t plate = 0; plate < 7; ++plate)
		{
			State offsets(7, 0);
			offsets[plate] = -1;
			topology.actions.push_back({offsets});
			offsets[plate] = 1;
			topology.actions.push_back({offsets});
		}
		const State initial(7, 3);
		const auto result = Solve(topology, initial);
		Check(result.status == SolveStatus::Solved && result.moves.size() == 21,
			"solve a seven-plate corner within the default search limits");
		Check(VerifySolution(topology, initial, result.moves), "replay all 21 seven-plate moves");
		Check(Solve(topology, initial).moves == result.moves, "large searches are deterministic");
		SearchLimits limits;
		limits.maxVisited = 10;
		const auto bounded = Solve(topology, initial, limits);
		Check(bounded.status == SolveStatus::BudgetExceeded && bounded.visited == limits.maxVisited,
			"directed search respects the visit budget");

		const Topology shortRoute{std::vector<PositionRange>(7, {0, 1}), {1, 0, 0, 0, 0, 0, 0},
			{{{1, 0, 0, 0, 0, 0, 0}}, {{0, 1, 0, 0, 0, 0, 0}}}};
		limits.maxVisited = 2;
		const auto atLimit = Solve(shortRoute, State(7, 0), limits);
		Check(atLimit.status == SolveStatus::Solved && atLimit.moves == std::vector<ActionId>{0} &&
			atLimit.visited == limits.maxVisited, "a goal admitted at the visit limit is returned");

		Topology directed{std::vector<PositionRange>(7, {0, 2}), {2, 0, 0, 0, 0, 0, 0},
			{{{1, 1, 0, 0, 0, 0, 0}}, {{0, -1, 0, 0, 0, 0, 0}}}};
		const State start(7, 0);
		const auto oneWay = Solve(directed, start);
		Check(oneWay.status == SolveStatus::Solved && oneWay.moves.size() == 4 &&
			VerifySolution(directed, start, oneWay.moves),
			"the large solver finds a shortest route with coupled one-way actions");
		directed.goal[0] = 0;
		Check(Solve(directed, {1, 0, 0, 0, 0, 0, 0}).status == SolveStatus::Unsolvable,
			"a one-way state outside the goal route is unreachable");
	}

	void TestNavigation()
	{
		const std::array<std::size_t, 3> plates{0, 1, 0};
		const Navigation nav{1, plates};
		Topology puzzle{{{0, 2}, {0, 1}}, {2, 1}, {{{1, 0}}, {{0, 1}}, {{-1, 0}}}};
		const State start{0, 0};
		Check(Solve(puzzle, start).moves == std::vector<ActionId>{0, 0, 1}, "default action order");
		Check(Solve(puzzle, start, {}, nav).moves == std::vector<ActionId>{1, 0, 0},
			"group repeated moves on a directed puzzle");
		Check(Solve(puzzle, start, {}, Navigation{2, plates}).status == SolveStatus::InvalidPuzzle &&
			Solve(puzzle, start, {}, Navigation{0, {}}).status == SolveStatus::InvalidPuzzle,
			"reject invalid selections and incomplete mappings");
		puzzle.actions[2] = {{2, 1}};
		Check(Solve(puzzle, start, {}, nav).moves == std::vector<ActionId>{2},
			"one distant action beats a longer route");
		puzzle.actions[1] = puzzle.actions[2];
		Check(Solve(puzzle, start, {}, Navigation{0, plates}).moves == std::vector<ActionId>{2},
			"consider equivalent actions on different plates");

		// Plate 0 is nearer to 1, but plate 3 is on the way to 4.
		const Topology detour{std::vector<PositionRange>(5, {0, 1}), {1, 1, 0, 0, 0},
			{{{1, 0, 0, 0, 0}}, {{1, 0, 0, 0, 0}}, {{0, 1, 0, 0, 0}}}};
		const std::array<std::size_t, 3> targets{0, 3, 4};
		Check(Solve(detour, State(5), {}, Navigation{1, targets}).moves == std::vector<ActionId>{1, 2},
			"optimize total travel even when a nearer equivalent action exists");

		const Topology partial{std::vector<PositionRange>(7, {0, 1}), {1, 1, 0, 0, 0, 0, 0},
			{{{1, 0, 0, 0, 0, 0, 0}}, {{0, 1, 0, 0, 0, 0, 0}}}};
		Check(Solve(partial, State(7), {}, Navigation{1, std::span(plates).first(2)}).moves ==
			std::vector<ActionId>{1, 0}, "A* includes equal-length alternatives");
	}

	void BenchmarkNavigation(const std::filesystem::path& directory)
	{
		for (const auto file : {"linked-sliders.txt", "recorded-six-plate-door.txt",
			"recorded-six-plate-chest.txt", "recorded-difficulty-four-chest.txt"})
		{
			std::ifstream input(directory / file);
			Check(input.good(), "cannot open benchmark fixture");
			const auto puzzle = ReadPuzzle(input);
			// Fixture files list both actions for each plate in top-to-bottom order.
			std::vector<std::size_t> plates;
			for (ActionId id = 0; id < puzzle.topology.actions.size(); ++id)
				plates.push_back(id / 2);
			const Navigation nav{puzzle.initial.size() - 1, plates};
			const auto taps = [&](const SolveResult& result)
			{
				Check(result.status == SolveStatus::Solved &&
					VerifySolution(puzzle.topology, puzzle.initial, result.moves), "benchmark route failed replay");
				auto selected = nav.selected;
				std::size_t total = 0;
				for (const auto id : result.moves)
				{
					total += std::max(selected, plates[id]) - std::min(selected, plates[id]);
					selected = plates[id];
				}
				return total;
			};
			const auto original = Solve(puzzle.topology, puzzle.initial);
			const auto optimized = Solve(puzzle.topology, puzzle.initial, {}, nav);
			const auto before = taps(original);
			const auto after = taps(optimized);
			Check(original.moves.size() == optimized.moves.size() && after <= before, "navigation regression");
			std::cout << file << " A/D " << original.moves.size() << " W/S " << before << " -> " << after << '\n';
		}
	}

	void TestCompleteCoupledSevenPlateSearch()
	{
		const Topology topology{std::vector<PositionRange>(7, {-3, 3}), State(7, 0), {
			{{1, 1, -1, -1, -1, 1, 0}}, {{-1, -1, 0, 1, -1, -1, -1}},
			{{0, 1, 1, 1, -1, -1, -1}}, {{-1, -1, 1, 1, -1, 1, -1}},
			{{1, 0, 1, 0, -1, -1, -1}}, {{0, 0, -1, 1, -1, 1, -1}},
			{{1, 1, -1, 1, 1, 0, -1}}, {{-1, 1, 0, -1, 0, 1, -1}},
			{{1, -1, -1, 1, 1, 0, 0}}, {{-1, 1, -1, -1, -1, 1, 0}},
			{{0, 1, 0, 0, -1, 1, 1}}, {{-1, 0, 0, 0, 1, -1, -1}},
			{{-1, 0, 1, 1, 1, 1, 1}}, {{0, -1, 1, -1, 1, -1, -1}}
		}};
		const State initial{-2, 3, -2, -1, 2, -2, 1};
		Check(Solve(topology, initial).status == SolveStatus::BudgetExceeded,
			"coupled lock exhausts the partial-model search budget");
		const SearchLimits limits{.maxVisited = SevenPlateStateCount, .stop = {}};
		const auto result = Solve(topology, initial, limits);
		const std::array<std::size_t, 14> plates{0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6};
		const auto optimized = Solve(topology, initial, limits, Navigation{6, plates});
		Check(optimized.status == SolveStatus::Solved && optimized.moves.size() == 27 &&
			VerifySolution(topology, initial, optimized.moves), "compact search preserves shortest route length");
		Check(result.status == SolveStatus::Solved && result.moves.size() == 27 && result.visited > 100'000 &&
			VerifySolution(topology, initial, result.moves), "full-model search replays a shortest coupled route");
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
	void TestImageRecognition()
	{
		using namespace locksmith::vision;
		constexpr std::size_t pitch = CalibratedWidth * 3u + 16;
		std::vector<std::uint8_t> pixels(pitch * CalibratedHeight, 150);
		const RgbFrame frame{CalibratedWidth, CalibratedHeight, pitch, pixels};
		const auto ReadCompared = [&] {
			constexpr auto region = RecognitionRegion;
			constexpr std::size_t cropPitch = region.width * 3 + 16;
			std::vector<std::uint8_t> crop(cropPitch * region.height);
			for (int y = 0; y < region.height; ++y)
				std::copy_n(pixels.data() + (region.y + y) * pitch + region.x * 3, region.width * 3,
					crop.data() + y * cropPitch);
			const auto full = ReadLock(frame);
			const auto cropped = ReadLock({region.width, region.height, cropPitch, crop, region.x, region.y});
			Check(full.status == cropped.status && full.confidence == cropped.confidence &&
				full.positions == cropped.positions && full.selected == cropped.selected &&
				full.allIconsDim == cropped.allIconsDim && full.pickCounter == cropped.pickCounter, "regional recognition matches the full image");
			return full;
		};
		Check(ReadCompared().status == Status::NoMatch, "blank frame never exposes a puzzle");
		Check(ReadLock({CalibratedWidth, CalibratedHeight, pitch, {}}).status == Status::UnsupportedFrame,
			"a truncated RGB view is rejected");

		// Painted hole centers for a synthetic frame at the calibration geometry.
		using Point = std::array<int, 2>;
		constexpr std::array<std::array<Point, 6>, 6> holes{{
			{{{209, 66}, {228, 76}, {248, 86}, {268, 97}, {308, 119}, {328, 131}}},
			{{{181, 82}, {200, 93}, {220, 103}, {240, 114}, {280, 137}, {300, 149}}},
			{{{115, 79}, {134, 89}, {152, 100}, {171, 110}, {191, 121}, {210, 132}}},
			{{{121, 116}, {141, 127}, {160, 138}, {180, 150}, {221, 173}, {241, 185}}},
			{{{110, 146}, {130, 157}, {150, 169}, {191, 193}, {212, 205}, {232, 218}}},
			{{{118, 186}, {160, 211}, {181, 224}, {202, 237}, {224, 250}, {246, 265}}}
		}};
		const auto paint = [&](Point point, int halfWidth, std::array<std::uint8_t, 3> rgb)
		{
			for (int dy = -1; dy <= 1; ++dy)
			{
				for (int dx = -halfWidth; dx <= halfWidth; ++dx)
				{
					const auto x = static_cast<std::size_t>(1330 + point[0] + dx);
					const auto y = static_cast<std::size_t>(245 + point[1] + dy);
					for (std::size_t channel = 0; channel < rgb.size(); ++channel)
						pixels[y * pitch + x * 3 + channel] = rgb[channel];
				}
			}
		};
		for (std::size_t plate = 0; plate < holes.size(); ++plate)
		{
			for (const auto point : holes[plate])
				paint(point, 3, {16, 16, 16});
			if (plate == 4)
			{
				const auto partial = ReadCompared();
				Check(partial.status == Status::Ambiguous && partial.positions.empty(),
					"a partial arrangement does not publish positions");
			}
		}

		const auto neutral = ReadCompared();
		Check(neutral.status == Status::Recognized && neutral.positions == State{1, 1, 3, 1, 0, -2},
			"all six synthetic positions are recovered with padded rows");
		Check(!neutral.selected, "equal plate colors leave selection unknown");

		for (const auto point : {Point{129, 190}, Point{149, 203}, Point{170, 215},
			Point{191, 228}, Point{213, 242}, Point{235, 255}})
			paint(point, 1, {135, 150, 174});
		const auto selected = ReadCompared();
		Check(selected.selected == std::size_t{5}, "cool plate color identifies the highlighted bottom plate");

		Check(!selected.allIconsDim, "missing difficulty HUD is not zero difficulty");
		const auto icon = [&](int x, std::uint8_t shade) {
			for (int y = 185; y <= 197; ++y)
				for (int dx = -4; dx <= 4; ++dx)
				{
					const bool solid = y >= 191 || y == 185 || std::abs(dx) == 3;
					std::fill_n(pixels.data() + pitch * y + (x + dx) * 3, 3, solid ? shade : 12);
				}
		};
		for (int x : {1615, 1638, 1661, 1684})
			icon(x, 63);
		Check(ReadCompared().allIconsDim, "all four dim padlocks warn in full and regional frames");
		for (int x : {1615, 1638, 1661, 1684})
		{
			icon(x, 235);
			Check(!ReadCompared().allIconsDim, "a lit padlock prevents the warning");
			icon(x, 63);
		}
		icon(1615, 0);
		Check(!ReadCompared().allIconsDim, "a missing icon cannot trigger a warning");

		std::ranges::fill(pixels, 150);
		for (std::size_t plate = 1; plate < 5; ++plate)
			for (const auto point : holes[plate])
				paint(point, 3, {16, 16, 16});
		Check(ReadCompared().status == Status::Ambiguous, "four rows without a selected plate may be a moving six-plate lock");
		Check(ReadFourPlateCandidate(frame) == State{1, 3, 1, 0}, "the lab can compare the ambiguous four-plate positions with its goal");
		for (const auto point : {Point{120, 149}, Point{140, 160}, Point{160, 172}, Point{180, 184},
			Point{201, 196}, Point{222, 209}})
			paint(point, 1, {135, 150, 174});
		const auto four = ReadCompared();
		Check(four.status == Status::Recognized && four.positions == State{1, 3, 1, 0} && four.selected == 3,
			"the four central tracks form a lock with a selected plate and both outer tracks absent");
		for (const auto point : holes.front())
			paint(point, 3, {16, 16, 16});
		Check(ReadCompared().status == Status::Ambiguous, "an outer track prevents a partial six-plate read as four");

		std::ranges::fill(pixels, 150);
		// Hole centers are relative to the common capture region.
		constexpr std::array<std::array<Point, 6>, 5> fivePlateHoles{{
			{{{195, 73}, {214, 83}, {233, 94}, {253, 104}, {294, 127}, {315, 139}}},
			{{{225, 122}, {266, 144}, {287, 156}, {308, 168}, {329, 181}, {352, 193}}},
			{{{196, 140}, {236, 163}, {257, 175}, {279, 187}, {300, 199}, {322, 212}}},
			{{{206, 182}, {227, 194}, {249, 207}, {271, 220}, {293, 233}, {315, 246}}},
			{{{38, 118}, {57, 130}, {76, 141}, {95, 152}, {114, 164}, {134, 176}}}
		}};
		for (const auto& row : fivePlateHoles)
			for (const auto point : row)
				paint(point, 4, {16, 16, 16});
		for (const auto point : {Point{205, 75}, Point{224, 86}, Point{244, 97}, Point{264, 108},
			Point{284, 119}, Point{305, 131}})
			paint(point, 1, {135, 150, 174});
		const auto five = ReadCompared();
		Check(five.status == Status::Recognized && five.positions == State{1, -2, -2, -3, 3} && five.selected == 0,
			"the centered five-plate layout recovers positions and selection");

		std::ranges::fill(pixels, 150);
		for (const auto& row : fivePlateHoles)
			for (const auto point : row)
				paint(point, 4, {16, 16, 16});
		for (const auto point : {Point{185, 38}, Point{204, 47}, Point{223, 57}, Point{242, 67},
			Point{262, 78}, Point{282, 88}})
			paint(point, 4, {16, 16, 16});
		Check(ReadCompared().status == Status::Ambiguous, "one outer plate suppresses a false five-plate reading");
		for (const auto point : {Point{144, 220}, Point{165, 233}, Point{187, 247}, Point{209, 261},
			Point{231, 275}, Point{254, 290}})
			paint(point, 4, {16, 16, 16});
		for (const auto point : {Point{133, 211}, Point{154, 224}, Point{175, 237}, Point{197, 251},
			Point{219, 265}, Point{242, 280}})
			paint(point, 1, {135, 150, 174});
		// Include a visible badge so the comparison covers pick count recognition.
		for (int y = 810; y <= 833; ++y)
			for (int x = 1558; x <= 1581; ++x)
			{
				auto* pixel = pixels.data() + y * pitch + x * 3;
				const bool digit = x >= 1563 && x <= 1566 && y >= 814 && y <= 829;
				pixel[0] = digit ? 0 : 240;
				pixel[1] = digit ? 0 : 180;
				pixel[2] = digit ? 0 : 120;
			}
		const auto seven = ReadCompared();
		Check(seven.pickCounter.has_value(), "the pick badge is recognized in the regional comparison");
		Check(seven.status == Status::Recognized && seven.positions == State{3, 1, -2, -2, -3, 3, -3} && seven.selected == 6,
			"the seven-plate layout recovers the outer plates and the highlighted bottom plate");
	}

	void TestGuidance()
	{
		Puzzle profile;
		profile.initial = {-1, -1, 0, 0, 0, 0};
		profile.topology.ranges.assign(6, {-3, 3});
		profile.topology.goal.assign(6, 0);
		for (std::size_t plate = 0; plate < 6; ++plate)
		{
			for (Position step : {Position{1}, Position{-1}})
			{
				Action action{State(6, 0)};
				action.offsets[plate] = step;
				profile.topology.actions.push_back(action);
				profile.actionNames.push_back("p" + std::to_string(plate + 1) + (step > 0 ? "-plus" : "-minus"));
			}
		}

		// Profile labels define the plates even when actions are reordered.
		std::swap(profile.topology.actions[0], profile.topology.actions[2]);
		std::swap(profile.actionNames[0], profile.actionNames[2]);
		Guidance guidance(profile);
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, profile.initial, 5};
		Check(!guidance.Observe(reading), "one frame cannot arm guidance");
		Check(guidance.Observe(reading) == Hint{1, 5, 'A', 2}, "opening hint starts at the nearer plate");
		reading.selected = 0;
		Check(guidance.Observe(reading) == Hint{0, 0, 'A', 2}, "selection changes update the hint");
		reading.positions[1] = 0;
		Check(!guidance.Observe(reading), "a changed state first hides guidance");
		Check(guidance.Observe(reading) == Hint{0, 0, 'A', 1}, "a deviation replans from the stable new state");

		const vision::Reading missing{vision::Status::NoMatch, {}, 0, {}, {}};
		for (int i = 0; i < 4; ++i)
			Check(!guidance.Observe(missing), "a missing lock immediately hides guidance");
		Check(!guidance.Observe(reading) && !guidance.Observe(reading), "after loss the profile requires the opening state");
	}

	void TestLearning()
	{
		using namespace std::chrono_literals;
		Learner learner;
		Learner::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 2, 0, 0, 0, 0}, 0};
		const auto sample = [&] { return learner.Observe(reading, time += 200ms); };
		Check(!sample(), "the learner waits for a stable baseline");
		const auto first = sample();
		Check(first && first->hint == Hint{0, 0, 'A', 0}, "an unknown effect is offered as a probe");
		learner.Key('A', time + 1ms);
		reading.positions = {-1, 1, 0, 0, 0, 0};
		Check(!sample(), "a changed frame alone does not teach the effect");
		const auto solved = sample();
		Check(solved && solved->learned == 1 && solved->hint == Hint{0, 0, 'A', 1},
			"one observed linked effect is enough to solve from the new state");
		reading.positions = {0, 0, 0, 0, 0, 0};
		Check(!sample(), "centered positions clear the learner");

		reading.positions = {0, 3, 0, 0, 0, 0};
		(void)sample();
		(void)sample();
		learner.Key('A', time + 1ms);
		(void)sample();
		const auto waiting = sample();
		Check(waiting && waiting->settling && waiting->learned == 0, "an unchanged frame waits for the move to settle");
		(void)sample();
		const auto blocked = sample();
		Check(blocked && blocked->learned == 0 && blocked->hint == Hint{0, 0, 'D', 0},
			"an unchanged probe is skipped at its current state without learning an effect");

		learner.Key('D', time + 1ms);
		learner.Key('D', time + 2ms);
		reading.positions[0] = -1;
		(void)sample();
		const auto overlapping = sample();
		Check(overlapping && overlapping->learned == 0, "overlapping taps cannot teach a move");
		learner.Key('A', time + 1ms);
		reading.selected = 1;
		reading.positions[0] = 0;
		(void)sample();
		const auto changedPlate = sample();
		Check(changedPlate && changedPlate->learned == 0, "a selection change cancels a pending probe");

		// The layout change must clear a probe even if the selected index stays the same.
		learner.Key('D', time + 1ms);
		reading.positions = {-2, 2, 0, 0, 0};
		(void)sample();
		const auto five = sample();
		Check(five && five->plateCount == 5 && five->learned == 0 && five->hint,
			"a five-plate lock starts with a clean learning session");
		learner.Key('A', time + 1ms);
		reading.positions = {-2, 3, 0, 0, 0};
		(void)sample();
		const auto fiveLearned = sample();
		Check(fiveLearned && fiveLearned->learned == 1, "the learner records effects on a five-plate lock");

		reading.positions = {0, 0, 0, 0, 0, 0, -2};
		reading.selected = 6;
		(void)sample();
		const auto seven = sample();
		Check(seven && seven->plateCount == 7 && seven->learned == 0, "the seven-plate lock starts with a clean model");
		learner.Key('A', time + 1ms);
		++reading.positions.back();
		(void)sample();
		const auto sevenLearned = sample();
		Check(sevenLearned && sevenLearned->learned == 1 && sevenLearned->hint == Hint{6, 6, 'A', 1},
			"the learner solves using an observed effect on plate seven");

		reading.positions = {0, 0, 0, -2};
		reading.selected = 3;
		(void)sample();
		const auto four = sample();
		Check(four && four->plateCount == 4 && four->learned == 0, "the four-plate lock starts with a clean model");
		learner.Key('A', time + 1ms);
		++reading.positions.back();
		(void)sample();
		const auto fourLearned = sample();
		Check(fourLearned && fourLearned->learned == 1 && fourLearned->hint == Hint{3, 3, 'A', 1},
			"the learner solves a four-plate lock using an observed effect");
	}

	void TestExhaustedDoorProbes()
	{
		using namespace std::chrono_literals;
		Learner learner;
		Learner::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 3, 3, 3, 3}, 4};
		const auto settle = [&] {
			(void)learner.Observe(reading, time += 400ms);
			return learner.Observe(reading, time += 400ms);
		};
		const auto probe = [&](std::size_t plate, char key, bool broke) {
			reading.selected = plate;
			const auto view = settle();
			Check(view && view->hint == Hint{plate, plate, key, 0} && !view->canRetryProbes,
				"try each available direction before suggesting a reset");
			learner.Key(key, time);
			if (broke)
			{
				learner.PickBroke({reading.positions, plate, key});
				reading.selected = 4;
			}
			return settle();
		};
		probe(0, 'A', false);
		probe(0, 'D', true);
		probe(1, 'D', false);
		probe(2, 'D', true);
		probe(3, 'D', false);
		const auto exhausted = probe(4, 'D', false);
		Check(exhausted && !exhausted->hint && exhausted->canRetryProbes && exhausted->learned == 0 &&
			!exhausted->searchFailure && settle() == exhausted, "no automatic retries on the five-plate door");
		AutoRun run;
		run.Start();
		Check(!run.Step(reading, exhausted, time, time, true) && !run.Active(), "exhaustion stops auto mode");
		learner.Key('R', time);
		Check(!learner.Observe(reading, time += 200ms), "reset requires a new stable reading");
		// After a break, prefer moving boundary pins before the interior pin.
		probe(1, 'D', true);
		probe(3, 'D', true);
		probe(4, 'D', true);
		const auto allBroken = probe(0, 'A', true);
		Check(allBroken && !allBroken->hint && !allBroken->canRetryProbes, "no retry offered for confirmed breaks");
		learner.Key('R', time);
		Check(settle() == allBroken, "reset does not reopen confirmed breaks on identical pins");

		// Learn 1D at the boundary, where it cannot be used a second time.
		learner.Reset();
		reading.selected = 0;
		(void)settle();
		learner.Key('D', time);
		reading.positions[0] = -3;
		(void)settle();
		probe(0, 'A', false);
		for (std::size_t i = 1; i < 5; ++i)
			probe(i, 'D', false);
		learner.Key('R', time);
		reading.selected = 0;
		const auto retry = settle();
		Check(retry && retry->learned == 1 && retry->hint == Hint{0, 0, 'A', 0},
			"retry retains the measured effect");
		learner.Key('A', time);
		reading.positions[0] = -2;
		const auto moved = settle();
		Check(moved && moved->learned == 2, "a successful retry teaches the previously unchanged action");
	}

	void TestDimConfirmation()
	{
		using namespace std::chrono_literals;
		AutoConfirmation confirmation;
		AutoRun::Time now{};
		Check(confirmation.Press(false, false, now) && confirmation.Press(false, true, now),
			"ordinary locks accept auto and resume on one press");
		Check(!confirmation.Press(true, false, now) && confirmation.Pending(now) == Confirmation::Auto,
			"first auto press only warns");
		Check(!confirmation.Press(true, true, now + 1s) && confirmation.Pending(now + 1s) == Confirmation::Resume,
			"switching to resume needs a separate confirmation");
		Check(confirmation.Press(true, true, now + 2s) && confirmation.Pending(now + 2s) == Confirmation::None,
			"second resume press consumes the confirmation");
		Check(!confirmation.Press(true, false, now + 3s) && confirmation.Pending(now + 8s) == Confirmation::None &&
			!confirmation.Press(true, false, now + 8s), "an expired warning cannot authorize auto");
		confirmation = {};
		Check(!confirmation.Press(true, false, now + 9s), "canceling the warning requires a new first press");

		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 3, 3, 3, 3}, 0};
		reading.allIconsDim = true;
		Learner learner;
		now += 10s;
		(void)learner.Observe(reading, now);
		const auto view = learner.Observe(reading, now += 200ms);
		Check(view && view->hint, "dim icons preserve manual guidance");
		Check(!AutoConfirmation::Mismatch({vision::Status::NoMatch, {}, 0, {}, {}}, 5) &&
			!AutoConfirmation::Mismatch({vision::Status::Ambiguous, {}, 0, {}, {}}, 5),
			"a transient unreadable frame does not cancel a confirmed request");
		Check(!AutoConfirmation::Mismatch(reading, 5) && AutoConfirmation::Mismatch(reading, 6) &&
			AutoConfirmation::Mismatch(reading, 0), "recognized locks must match the confirmed layout");
		reading.allIconsDim = false;
		Check(AutoConfirmation::Mismatch(reading, 5) && !AutoConfirmation::Mismatch(reading, 0),
			"recognized normal locks reject old dim confirmations");
		reading.allIconsDim = true;
		AutoRun run;
		if (confirmation.Press(true, false, now))
			run.Start(reading.positions.size());
		Check(run.Step(reading, view, now, now, true) == 'A', "confirmed run can probe the five-plate door");
		learner.Key('A', now);
		++reading.positions[0];
		(void)learner.Observe(reading, now += 200ms);
		const auto learned = learner.Observe(reading, now += 200ms);
		Check(learned && learned->learned == 1, "the confirmed probe teaches an effect");
		run.Stop();
		run.Start();
		Check(!run.Step(reading, learned, now, now, true) && !run.Active(), "override lasts only one run");
		run.Start(6);
		Check(!run.Step(reading, learned, now, now, true) && !run.Active(), "override cannot cross plate counts");
	}

	void TestAutoRun()
	{
		using namespace std::chrono_literals;
		AutoRun run;
		AutoRun::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 2, 0, 0, 0}, 1};
		std::optional<LearningView> view = LearningView{
			.hint = Hint{0, 1, 'A', 2}, .plateCount = 5, .expectedMove = State{-1, 1, 0, 0, 0}};
		const auto sample = [&](bool ready = true) {
			time += 200ms;
			return run.Step(reading, view, time, time + 1ms, ready);
		};
		Check(!sample(), "auto mode begins disabled");
		run.Start();
		reading.allIconsDim = true;
		Check(!sample() && !run.Active(), "dim difficulty cancels before the first auto key");
		reading.allIconsDim = false;
		Check(!sample(), "clearing the warning cannot silently restart auto");
		run.Start();
		Check(!sample(false) && sample() == 'W', "auto mode selects one plate after input is ready");
		Check(!sample() && !sample(), "an unchanged selection cannot trigger a second tap");
		reading.selected = 0;
		view->hint->selected = 0;
		Check(!sample() && sample() == 'A', "two readings of the expected selection allow the move");
		Check(!sample() && !sample(), "a known move waits for the predicted pin positions");
		reading.positions = {-1, 1, 0, 0, 0};
		view->hint->remaining = 1;
		view->expectedMove = State(5, 0);
		Check(!sample() && sample() == 'A', "the predicted positions advance the solution");
		reading.positions[1] = 1;
		reading.positions[0] = 0;
		Check(!sample() && !sample() && !run.Active(), "a different stable position stops auto without another key");

		run.Start();
		view->expectedMove.reset();
		view->hint = Hint{0, 0, 'A', 0};
		Check(sample() == 'A', "auto mode can collect unknown move effects");
		Check(!sample() && !sample() && !sample() && !sample(), "an unacknowledged probe never repeats automatically");
		view->hint = Hint{0, 0, 'D', 0};
		Check(sample() == 'D', "a settled blocked probe allows a different exploration move");
		run.Expire(time + 2s);
		Check(!run.Active() && !sample(), "loss of confirmation times out without sending another key");

		run.Start();
		reading.positions = {-1, 0, 0, 0, 0};
		view->hint = Hint{0, 0, 'A', 1};
		view->expectedMove = State(5, 0);
		Check(sample() == 'A', "auto sends the final known move once");
		reading = {vision::Status::NoMatch, {}, 0, {}, {}};
		view.reset();
		Check(!run.Step(reading, view, time, time + 2ms, true) && run.Active(), "a pre-tap frame cannot indicate that the lock closed");
		Check(!sample() && run.Active(), "a single missing frame does not finish auto mode");
		Check(!sample() && !run.Active(), "the lock closing after the final move ends auto mode without a timeout");
	}

	void TestAutoInputLimits()
	{
		using namespace std::chrono_literals;
		AutoRun run;
		AutoRun::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, State(7, 1), 0};
		std::optional<LearningView> view = LearningView{.plateCount = 7};
		const auto tap = [&] {
			for (int frame = 0; frame < 2; ++frame)
			{
				time += 200ms;
				if (auto key = run.Step(reading, view, time, time + 1ms, true))
					return key;
			}
			return std::optional<char>{};
		};

		run.Start();
		for (unsigned move = 0; move < 160; ++move)
		{
			const std::size_t target = move % 2 ? 0 : 6;
			const char key = reading.positions[target] == 1 ? 'A' : 'D';
			view->hint = Hint{target, *reading.selected, key, 160 - move};
			view->expectedMove = reading.positions;
			(*view->expectedMove)[target] += key == 'A' ? 1 : -1;
			while (*reading.selected != target)
			{
				const bool down = *reading.selected < target;
				Check(tap() == (down ? 'S' : 'W'), "navigation is independent of the plate move budget");
				if (down)
					++*reading.selected;
				else
					--*reading.selected;
				view->hint->selected = *reading.selected;
			}
			Check(tap() == key, "auto mode keeps moving after more than 160 combined inputs");
			reading.positions = *view->expectedMove;
		}
		Check(!tap() && !run.Active() && run.InputLimitReached(), "the A/D move budget still stops runaway input");

		run.Start();
		for (int navigation = 0; navigation < 6; ++navigation)
		{
			const bool down = *reading.selected == 0;
			view->hint = Hint{down ? 1u : 0u, *reading.selected, 'A', 1};
			Check(tap() == (down ? 'S' : 'W'), "confirmed selection advances up to one traversal");
			reading.selected = down ? 1u : 0u;
		}
		view->hint = Hint{1, 0, 'A', 1};
		Check(!tap() && !run.Active() && run.InputLimitReached(), "a changing hint cannot navigate indefinitely");
	}

	void TestAutoPickRecovery(bool dim)
	{
		using namespace std::chrono_literals;
		Learner learner;
		AutoRun run;
		AutoRun::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 2, 0, 0, 0, 0}, 0};
		reading.allIconsDim = dim;
		reading.pickCounter = vision::PickCounter{0xffu};
		(void)learner.Observe(reading, time += 200ms);
		(void)learner.Observe(reading, time += 200ms);
		learner.Key('A', time + 1ms);
		reading.positions = {-1, 1, 0, 0, 0, 0};
		(void)learner.Observe(reading, time += 200ms);
		const auto learned = learner.Observe(reading, time += 200ms);
		Check(learned && learned->learned == 1, "the pre-break model includes a move effect");

		reading.selected = 4;
		(void)learner.Observe(reading, time += 200ms);
		(void)learner.Observe(reading, time += 200ms);
		run.Start(dim ? reading.positions.size() : 0);
		auto probe = *learned;
		probe.hint = Hint{4, 4, 'D', 0};
		probe.expectedMove.reset();
		Check(run.Step(reading, probe, time, time + 1ms, true) == 'D', "auto sends the probe that breaks the pick");
		learner.Key('D', time + 1ms);

		const auto sample = [&] {
			time += 200ms;
			const auto broken = run.ObservePick(reading, time);
			if (broken)
				learner.PickBroke(*broken);
			const auto view = learner.Observe(reading, time, {}, run.ReplacingPick(time));
			return run.Step(reading, view, time, time + 1ms, true);
		};
		reading.selected.reset();
		(void)sample();
		reading.pickCounter = vision::PickCounter{0xff00u};
		Check(!sample() && run.ReplacingPick(time), "the changed badge pauses further taps");
		Check(!sample(), "the confirmed break waits for the replacement");
		const auto pins = reading.positions;
		reading.allIconsDim = false;
		reading.status = vision::Status::NoMatch;
		reading.positions.clear();
		for (int i = 0; i < 15; ++i)
			Check(!sample() && run.Active(), "the model survives the pick replacement animation");
		reading.status = vision::Status::Recognized;
		reading.positions = pins;
		reading.allIconsDim = dim;
		reading.selected = 5;
		Check(!sample() && sample() == 'W', "the replacement resumes from the reset selection");
		Check(run.Active() && !run.ReplacingPick(time), "the runner returns to auto mode with the learned route");
	}

	void TestThirdBreakReset()
	{
		using namespace std::chrono_literals;
		AutoRun run;
		Learner learner;
		AutoRun::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {-2, 2, 0, 0, 0, 0}, 0};
		const auto sample = [&] {
			time += 200ms;
			if (const auto broken = run.ObservePick(reading, time))
				learner.PickBroke(*broken);
			return learner.Observe(reading, time, {}, run.ReplacingPick(time));
		};
		(void)sample();
		(void)sample();
		learner.Key('A', time);
		reading.positions = {-1, 1, 0, 0, 0, 0};
		(void)sample();
		(void)sample();
		run.Start();
		reading.pickCounter = vision::PickCounter{0xffu};
		for (std::size_t plate = 2; plate <= 4; ++plate)
		{
			reading.selected = plate;
			const LearningView probe{.hint = Hint{plate, plate, 'D', 0}, .plateCount = 6};
			time += 200ms;
			Check(run.Step(reading, probe, time, time + 1ms, true) == 'D', "send a distinct probe");
			learner.Key('D', time + 1ms);
			reading.pickCounter = vision::PickCounter{plate == 3 ? 0xffu : 0xff00u};
			(void)sample();
			const auto confirmed = sample();
			(void)run.Step(reading, confirmed, time, time + 1ms, false);
			const auto settled = sample();
			(void)run.Step(reading, settled, time, time + 1ms, false);
		}
		Check(!run.Active() && run.ReplacingPick(time), "third break stops input while preserving recovery");
		reading.status = vision::Status::NoMatch;
		for (int i = 0; i < 6; ++i)
			(void)sample();
		reading.status = vision::Status::Recognized;
		reading.positions.assign(6, 0);
		(void)sample();
		reading.positions = {-2, 2, 0, 0, 0, 0};
		(void)sample();
		const auto reset = sample();
		Check(reset && reset->learned == 1 && reset->hint == Hint{0, 4, 'A', 2},
			"replan from reset pins with the original effect and unchanged selection");
		Check(!run.Step(reading, reset, time, time + 1ms, true) && !run.ReplacingPick(time + 6s),
			"recovery expires without restarting auto input");
	}

	void TestLinkedBoundaryProbe()
	{
		using namespace std::chrono_literals;
		Learner learner;
		Learner::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {1, 3, 0, 0, 0, 0}, 1};
		const auto settle = [&] {
			(void)learner.Observe(reading, time += 200ms);
			return learner.Observe(reading, time += 200ms);
		};
		(void)settle();
		learner.Key('D', time + 1ms);
		reading.positions[1] = 2;
		const auto learned = settle();
		Check(learned && learned->learned == 1, "the inward move on plate two is known");

		// A replacement pick resets plate two to its limit. Plate one may push it past +3.
		reading.positions[1] = 3;
		learner.PickBroke({reading.positions, 2, 'D'});
		const auto retry = settle();
		Check(retry && retry->hint == Hint{1, 1, 'D', 0},
			"clear a linked boundary with a known move before probing another plate");
		learner.Key('D', time + 1ms);
		reading.positions[1] = 2;
		const auto probe = settle();
		Check(probe && probe->hint == Hint{0, 1, 'A', 0}, "probe once linked pins have room");
	}

	void TestResumeAndAlternateProbe()
	{
		using namespace std::chrono_literals;
		Learner learner;
		Learner::Time time{};
		vision::Reading reading{vision::Status::Recognized, {}, 1.0, {0, -1, 0, 0, 0, 0}, 0};
		const auto sample = [&] { return learner.Observe(reading, time += 200ms); };
		(void)sample();
		(void)sample();
		learner.Key('A', time + 1ms);
		reading.positions[0] = 1;
		(void)sample();
		const auto beforeBreak = sample();
		Check(beforeBreak && beforeBreak->learned == 1 && beforeBreak->hint == Hint{0, 0, 'D', 0},
			"the learner initially suggests the unmeasured reverse effect");
		learner.PickBroke({{2, -1, 0, 0, 0, 0}, 0, 'D'});
		(void)sample();
		const auto afterBreak = sample();
		Check(afterBreak && afterBreak->hint == Hint{1, 0, 'A', 0},
			"a probe that broke a pick is deprioritized even at a different position");

		const vision::Reading missing{vision::Status::NoMatch, {}, 0, {}, {}};
		for (int i = 0; i < 4; ++i)
			(void)learner.Observe(missing, time += 200ms);
		(void)sample();
		const auto reopened = sample();
		Check(reopened && reopened->learned == 0, "opening another lock starts a fresh model by default");
		Check(!learner.Resume(5) && learner.Resume(6), "a deliberate resume requires the previous plate count");
		(void)sample();
		const auto resumed = sample();
		Check(resumed && resumed->learned == 1 && resumed->hint == afterBreak->hint,
			"resuming retains learned effects and the priority of alternate probes");
	}

}

int main(int argc, char** argv)
{
	if (argc == 3 && std::string_view(argv[1]) == "--benchmark")
	{
		BenchmarkNavigation(argv[2]);
		return 0;
	}
	if (argc != 1)
		return 2;
	TestNavigation();
	TestOverlayState();
	TestCaptureCadence();
	TestMoveEffects();
	TestPuzzleIntegers();
	TestShortestSolutionAndReplay();
	TestLimitsAndValidation();
	TestSevenPlateSearch();
	TestCompleteCoupledSevenPlateSearch();
	TestImageRecognition();
	TestGuidance();
	TestLearning();
	TestExhaustedDoorProbes();
	TestDimConfirmation();
	TestAutoRun();
	TestAutoInputLimits();
	TestAutoPickRecovery(false);
	TestAutoPickRecovery(true);
	TestThirdBreakReset();
	TestLinkedBoundaryProbe();
	TestResumeAndAlternateProbe();
	std::cout << "Locksmith solver and vision tests passed\n";
}
