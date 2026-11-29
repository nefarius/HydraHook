"""Extract and verify the local, full-resolution six-plate recording fixtures."""

import argparse
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lab", type=Path, help="path to the built Locksmith Lab")
    parser.add_argument("recording", type=Path, help="path to the local 1080p source recording")
    args = parser.parse_args()
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg is None:
        parser.error("ffmpeg is required to extract the test frames")

    lab = args.lab.resolve()
    fixtures = Path(__file__).resolve().parent / "fixtures"
    transcript = fixtures / "recorded-six-plate-frames.tsv"
    puzzle = fixtures / "recorded-six-plate-door.txt"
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
                 str(args.recording.resolve()), "-frames:v", "1", "-c:v", "ppm", str(image)],
                check=True,
            )
            if not image.is_file():
                raise SystemExit(f"{time}s: recording has no frame at this timestamp")
            command = [str(lab), "--image", str(image)]
            if time == "9.00":
                command.extend(("--puzzle", str(puzzle)))
            result = subprocess.run(command, capture_output=True, text=True, check=False)
            lines = result.stdout.splitlines()
            if positions == "-":
                status = "Ambiguous lock geometry" if selected == "ambiguous" else "No matching lock geometry"
                expected = [status]
                exit_code = 5
            else:
                expected = [f"Positions: {positions}", f"Selected plate: {selected}"]
                if time == "9.00":
                    expected.append("Verified solution (21 moves)")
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
    if measured != offsets.keys():
        raise SystemExit("The recording transcript must cover every supplied action")
    print(f"Verified {len(entries)} frames, {len(measured)} recorded moves, and the 21-move opening-state solution")


if __name__ == "__main__":
    main()
