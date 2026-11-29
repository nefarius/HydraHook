# HydraHook-LocksmithLab

The lab reads calibrated layouts with four through seven plates from a rendered screenshot and solves slider puzzles from an explicit action table. It replays the result before printing move names. It requires a C++23 compiler. Build the sample and its tests with the `Release_LIB` solution configuration.

Use the root [build guide](../../README.md#how-to-build) for the versioned toolchain and submodule setup. Set up the vcpkg submodule or configure `VCPKG_INSTALLATION_ROOT` before invoking MSBuild. `Directory.Build.props` imports `vcpkg.props` even for the lab, which has no vcpkg libraries of its own.

```powershell
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 "/t:samples\HydraHook-LocksmithLab;tests\HydraHook-LocksmithTests"
bin\x64\HydraHook-LocksmithTests.exe
bin\x64\HydraHook-LocksmithLab.exe --puzzle tests\Locksmith\fixtures\linked-sliders.txt
```

## Puzzle input

Use four lines in order, starting with `min`, `max`, `initial`, and `goal`. Follow each keyword with one signed integer per plate, in top-to-bottom order. Each `move` line supplies a unique name and the complete signed offsets in the same order. Whitespace separates fields and `#` starts a comment. This text format uses the standard library and keeps the solver fixture independent of the eventual screenshot metadata schema.

```text
min -2 -2
max  2  2
initial 1 -1
goal    0  0
move top-left -1 1
move top-right 1 -1
```

The lab prints the number of visited states, elapsed solve time, and the verified shortest sequence when found. Exit codes are `0` for a verified solution, `1` for an input or verification error, `2` for an unreachable goal, `3` for an exhausted search budget, and `4` for solver cancellation. The lab uses the default budget of 100,000 visited states and one second.

## Screenshot input

Use a full-size, uncropped 1920×1080 SDR screenshot. The reader reports the top-to-bottom positions and currently highlighted plate for a recognized layout. On Windows it reads PNG, BMP, and other WIC-supported files. Builds on other platforms read 8-bit binary RGB PPM, which Windows also accepts.

```powershell
bin\x64\HydraHook-LocksmithLab.exe --image opening.png
bin\x64\HydraHook-LocksmithLab.exe --image opening.png --puzzle tests\Locksmith\fixtures\recorded-six-plate-door.txt
```

With both options, the observed positions replace the puzzle file's initial state. Supply an action table measured for the photographed lock at its current training level. Action names in the recorded table describe increasing or decreasing the pin index, in top-to-bottom plate order. The observed screen displacement of the moving plate is opposite the pin-index change. A frame at the goal reports zero moves even after the selection highlight clears. Exit code `5` means geometry was absent or ambiguous, or that an unsolved frame had no unambiguous plate highlight.
