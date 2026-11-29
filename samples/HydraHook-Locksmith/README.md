# HydraHook-Locksmith

Locksmith is an in-development visual assistant for the Gothic 1 Remake lockpicking minigame. The offline milestone includes the C++23 solver, calibrated screenshot recognition, and a [command-line lab](../HydraHook-LocksmithLab/). The [D3D12 capture utility](../../docs/locksmith/frame-capture.md) passed synthetic WARP tests and a live one-shot capture of a Gothic lock. The planned x64 injectable sample still needs overlay integration.

The solver accepts bounded plate positions, an explicit goal, and a signed offset for every plate in every action. It applies each action atomically and performs breadth-first search in the supplied action order. Results distinguish an unreachable goal, an exhausted budget, cancellation, and invalid input. Callers should replay a successful result with `VerifySolution` before publishing guidance. Tests exercise synthetic movement and a recorded six-plate door. The screenshot reader recovers positions and selection for the recorded 1080p layout. The lab applies an action table only when the caller supplies one for that lock.

See the [implementation progress](../../docs/locksmith/implementation-progress.md), [gameplay investigation](../../docs/locksmith/puzzle-mechanics.md), and [fixture collection workflow](../../docs/locksmith/fixture-collection.md).
