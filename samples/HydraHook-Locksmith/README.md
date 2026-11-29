# HydraHook-Locksmith

Locksmith is an in-development visual assistant for the Gothic 1 Remake lockpicking minigame. The offline milestone includes the C++23 solver, calibrated screenshot recognition, and a [command-line lab](../HydraHook-LocksmithLab/). The [D3D12 capture utility](../../docs/locksmith/frame-capture.md) passed synthetic WARP tests and a live one-shot capture of a Gothic lock. The planned x64 injectable sample still needs overlay integration.

The solver accepts bounded plate positions, an explicit goal, and a signed offset for every plate in every action. It applies each action atomically and performs breadth-first search in the supplied action order. Results distinguish an unreachable goal, an exhausted budget, cancellation, and invalid input. Callers should replay a successful result with `VerifySolution` before publishing guidance. Tests exercise synthetic movement and a recorded six-plate door. The screenshot reader recovers positions and selection for the recorded 1080p layout. The lab applies an action table only when the caller supplies one for that lock.

See the [implementation progress](../../docs/locksmith/implementation-progress.md), [gameplay investigation](../../docs/locksmith/puzzle-mechanics.md), and [fixture collection workflow](../../docs/locksmith/fixture-collection.md).

## Live overlay preview

The x64 DLL uses the recorded presentation queue from startup. Put the action table for the intended chest beside the DLL as `Locksmith-profile.txt` before launching. The fixture directory contains tables for the measured difficulty-3 and difficulty-4 chests. Load the matching chest at its opening state with the game at 1920×1080.

The overlay waits for two matching position readings and highlights the next plate. It shows the W or S selection steps when needed, followed by the A or D move. It replans from stable changes and hides guidance during missing or ambiguous reads. Game input remains with the player. The overlay submits its draw after capture, on the same queue.

For the Gothic VM test, run the startup diagnostic launcher with `--locksmith` and keep `HydraHook-Locksmith.dll` beside it. The launch helper accepts the path to Gothic's shipping executable and the game's existing command line.
