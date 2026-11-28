# HydraHook-LocksmithLab

The lab solves a manually specified slider puzzle and replays the result before printing move names. It requires a C++23 compiler. Build the sample and its tests with the `Release_LIB` solution configuration.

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

The lab prints the number of visited states, elapsed solve time, and the verified shortest sequence when found. Exit codes are `0` for a verified solution, `1` for an input or verification error, `2` for an unreachable goal, `3` for an exhausted search budget, and `4` for solver cancellation. The lab uses the default budget of 100,000 visited states and one second. Image loading and annotation are pending representative gameplay fixtures.
