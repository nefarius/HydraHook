"""Extract and verify the local, full-resolution six-plate recording fixtures."""

import argparse
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


def verify_frames(ffmpeg, lab, recording, transcript, puzzle, solutions):
    entries = [
        line.split("\t")
        for line in transcript.read_text(encoding="utf-8").splitlines()
        if line and not line.startswith("#")
    ]
    offsets = {}
    for line in puzzle.read_text(encoding="utf-8").splitlines():
        if line.startswith("move "):
            _, name, *values = line.split()
            offsets[name] = tuple(map(int, values))

    previous = None
    measured = set()
    with TemporaryDirectory() as temp:
        image = Path(temp) / "frame.ppm"
        for time, positions, selected, *actions in entries:
            image.unlink(missing_ok=True)
            subprocess.run(
                [ffmpeg, "-nostdin", "-loglevel", "error", "-y", "-ss", time, "-i",
                 str(recording.resolve()), "-frames:v", "1", "-c:v", "ppm", str(image)],
                check=True,
            )
            if not image.is_file():
                raise SystemExit(f"{time}s: recording has no frame at this timestamp")
            command = [str(lab), "--image", str(image)]
            if time in solutions:
                command.extend(("--puzzle", str(puzzle)))
            result = subprocess.run(command, capture_output=True, text=True, check=False)
            lines = result.stdout.splitlines()
            if positions == "-":
                status = "Ambiguous lock geometry" if selected == "ambiguous" else "No matching lock geometry"
                expected = [status]
                exit_code = 5
            else:
                expected = [f"Positions: {positions}", f"Selected plate: {selected}"]
                if time in solutions:
                    expected.extend(solutions[time])
                exit_code = 0
                current = tuple(map(int, positions.split()))
                if actions:
                    action, = actions
                    expected_plate = action.split("-")[0][1:]
                    if previous is None or previous[1] != selected or selected != expected_plate:
                        raise SystemExit(f"{time}s: {action} has inconsistent selection labels")
                    delta = tuple(after - before for before, after in zip(previous[0], current, strict=True))
                    if delta != offsets[action]:
                        raise SystemExit(f"{time}s: {action} offset {delta} differs from {offsets[action]}")
                    measured.add(action)
                previous = (current, selected)
            if result.returncode != exit_code or any(line not in lines for line in expected):
                raise SystemExit(f"{time}s: expected {expected} with exit {exit_code}\n"
                                 f"Actual output (exit {result.returncode}):\n{result.stdout}{result.stderr}")
    return len(entries), measured, set(offsets)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lab", type=Path, help="path to the built Locksmith Lab")
    parser.add_argument("recording", type=Path, help="path to the local 1080p source recording")
    parser.add_argument("--unlock-recording", type=Path, help="path to the local clip showing the final move")
    args = parser.parse_args()
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        parser.error("ffmpeg is required to extract the test frames")

    lab = args.lab.resolve()
    fixtures = Path(__file__).resolve().parent / "fixtures"
    puzzle = fixtures / "recorded-six-plate-door.txt"
    count, measured, offsets = verify_frames(
        ffmpeg, lab, args.recording, fixtures / "recorded-six-plate-frames.tsv", puzzle,
        {"9.00": ["Verified solution (21 moves)"]},
    )
    if measured != offsets:
        raise SystemExit("The recording transcript must cover every supplied action")
    print(f"Verified {count} frames, {len(measured)} recorded moves, and the 21-move opening-state solution")

    if args.unlock_recording:
        count, _, _ = verify_frames(
            ffmpeg, lab, args.unlock_recording, fixtures / "recorded-six-plate-unlock.tsv", puzzle,
            {"6.50": ["Verified solution (1 move)", "p6-minus"], "7.60": ["Verified solution (0 moves)"]},
        )
        print(f"Verified {count} unlock frames, the final move, and the completed state")


if __name__ == "__main__":
    main()
