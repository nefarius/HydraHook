# HydraHook-Locksmith

The overlay uses four fenced D3D12 frame slots. CPU readback polling runs outside the overlay session lock. Live capture reads a 500×675 rectangle around the difficulty icons, lock and pick counter every two seconds while looking for a lock and every 200 ms after recognition. It returns to the idle cadence after a second without a match, with fast capture retained while auto mode is active. The hint panel sizes its background to fit all three lines. The `Locksmith D3D12 overlay draws` log line reports [submission and skip counts](../README.md#samples) every 256 recorded outcomes.

Locksmith is a visual assistant for the Gothic 1 Remake lockpicking minigame. It includes an x64 D3D12 overlay and a [command-line lab](../HydraHook-LocksmithLab/) that share a C++23 solver and calibrated screenshot recognition. The [public D3D12 readback API](../../docs/locksmith/frame-capture.md) passed synthetic WARP tests and a live one-shot capture of a Gothic lock.

The solver accepts bounded plate positions, an explicit goal, and a signed offset for every plate in every action. It applies each action atomically. It uses breadth-first search for up to six plates and a shortest-path search guided by the remaining pin distances for larger locks. With all 14 effects learned on a seven-plate lock, the overlay can search the full seven-position state space using a compact breadth-first search on its worker. Results distinguish an unreachable goal, an exhausted budget, cancellation, and invalid input. Callers should replay a successful result with `VerifySolution` before publishing guidance. Tests exercise synthetic movement and a recorded six-plate door. The screenshot reader recovers positions and selection for the recorded 1080p layout. The lab applies an action table only when the caller supplies one for that lock.

See the [implementation progress](../../docs/locksmith/implementation-progress.md), [gameplay investigation](../../docs/locksmith/puzzle-mechanics.md), and [fixture collection workflow](../../docs/locksmith/fixture-collection.md).

The signed x64 HydraHook release archive includes `HydraHook-Locksmith.dll`. [HydraHook releases](https://github.com/nefarius/HydraHook/releases)

## Build

Install the [versioned Visual Studio and Windows SDK prerequisites](../../README.md#prerequisites). From a Visual Studio Developer PowerShell at the repository root, initialize the submodules and build the x64 sample.

```powershell
git submodule update --init --recursive
.\prepare-deps.bat x64
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 '/t:samples\HydraHook-Locksmith;tests\HydraHook-LaunchCaptureProbe'
```

The DLL and launch helper are written to `bin\x64`.

## Navigation benchmark

Both profile and learned guidance minimize A/D moves first. Among equally short solutions using known effects, the solver minimizes W/S taps from the highlighted plate through the last action. It works backward from the goal, keeping the cheapest continuation for each possible selection at each position on a shortest path. Moving toward the suggested plate keeps the route optimal. Moving outside that segment or changing the pins triggers a new plan. Probe selection during learning is unchanged.

Run from the repository root in Developer PowerShell after installing the prerequisites above.

```powershell
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 '/t:tests\HydraHook-LocksmithTests'
.\bin\x64\HydraHook-LocksmithTests.exe --benchmark tests\Locksmith\fixtures
```

Each run starts on the bottom plate with the fixture's complete action table. Both routes must replay to the goal. The baseline uses the solver's default action order. Counts exclude learning probes, retries and animation time.

| Fixture | A/D in both | Baseline W/S | Optimized W/S |
| --- | ---: | ---: | ---: |
| Synthetic linked sliders | 5 | 4 | 2 |
| Recorded six-plate door | 21 | 22 | 8 |
| Recorded six-plate chest | 20 | 32 | 11 |
| Recorded difficulty-four chest | 19 | 34 | 10 |

## Live overlay preview

Run Gothic at 1920×1080 and open a lock with a calibrated layout of four through seven plates. With no `Locksmith-profile.txt` beside the x64 DLL, the overlay learns the effects of individual A and D taps from stable before-and-after frames. Follow the suggested plate with W or S, wait for the overlay to show `Tap A` or `Tap D`, then tap once and wait for the next hint. The overlay starts giving solution moves as soon as the observed effects provide a replayable path to the centered pins. Learned effects are kept for the current lock session. When all effects are known, the overlay distinguishes a search limit from a lock state with no route under the learned effects.

For a previously measured chest, put its action table beside the DLL as `Locksmith-profile.txt` before injecting and open that chest at its starting state. The fixtures include tables for the measured difficulty-3 and difficulty-4 chests.

The overlay waits for two matching position readings and highlights the next plate. A newly opened lock can take up to about 2.2 seconds to show its first hint while capture switches from the idle cadence. It shows the W or S selection steps when needed, followed by the A or D move. While plates move, the panel keeps the last progress count, dims the previous arrow and shows **Waiting for plates** in place of key instructions. A confirmed pick break removes the arrow and shows **Replacing broken pick** during recovery. The panel clears when the lock disappears or the display data expires after 800 ms. Only fresh guidance can drive automatic input. Manual guidance is enabled by default. The overlay submits its draw after capture, on the same queue.

When all four difficulty padlocks are dim, the first **Ctrl+Shift+F8** (auto) or **Ctrl+Shift+F7** (resume) shows a warning without sending input. With Gothic focused and the hint still visible, press the same shortcut again within five seconds to proceed for one run. Changing shortcuts starts a new confirmation. Manual lock controls, focus loss or leaving the lock cancel the prompt. Move hints remain available. On one five-plate door, the untrained character broke picks without moving any plates and the trained character could solve it. The icons alone cannot tell us whether a lock is solvable.

Press **Ctrl+Shift+F8** while a lock hint is visible to start auto mode. It sends a single key to the foreground Gothic window, then checks the captured plate selection or pin positions before sending another. It can learn effects from its own probes and checks known moves against the model. When the pick counter changes during a tap, auto mode waits for the replacement pick and replans from the new selection using the effects already learned. If the plates reset, it replans from the settled positions using the learned effects. Auto input stops on the third break in one run or if a replacement cannot be confirmed. After the third break, the learner allows six seconds for the reset animation before normal lock-loss detection resumes. Press **Ctrl+Shift+F8** to start another run on the same open lock. Press the combo again or use a lock control to stop. Loss of focus or an unconfirmed move also stops the run. Each run allows up to 160 A/D taps. W/S navigation has a separate limit of one end-to-end traversal between taps.

If the overlay shows **No new moves**, the learner has run out of probes and some taps produced no visible change. Auto mode stops to conserve picks. Press **R** to reset the lock and let the learner reconsider those taps, even if the pins return to the same positions. It retains learned effects and skips directions that caused a confirmed pick break at those positions. Wait for a hint and press **Ctrl+Shift+F8** to restart auto mode. A retry can still cost picks.

After reloading a save in the same Gothic session, reopen the same lock and press **Ctrl+Shift+F7** to resume auto mode with the previous model. Use F7 only for the same lock because nearby locks can share a plate count. The last model stays in memory while the DLL is loaded. After a break, the learner still prefers untried probes. It can first use known moves to bring other pins away from their limits, reducing the risk that a linked pin blocks the probe. It retries failed directions only when it finds no untried route.

Inject `HydraHook-Locksmith.dll` into a running Gothic process. On a supported DXGI build, HydraHook can verify the existing swap chain’s queue. On other builds, capture starts when the swap chain provides the queue or HydraHook records an exact association. The startup launcher can observe swap-chain creation on those builds. The sample uses the public queue and resize APIs. When loaded at startup, it sets `Shutdown.DisableThreadQuitMonitoring` so a splash thread can exit independently.

```powershell
.\HydraHook-LaunchCaptureProbe.exe --locksmith 'C:\path\to\G1R-Win64-Shipping.exe'
```

For a running Gothic session where the exact queue is unavailable, create an empty `Locksmith-allow-runtime-queue.txt` beside the DLL before injecting. This opts into the device's last observed direct queue. It is a compatibility path because a queue on the same device may not own presentation. The overlay stops submitting on that path if the observed queue changes. The first readback log identifies the path it used.

During resize, the sample pauses submissions and tries to drain the GPU. A timeout defers the current call with `DXGI_ERROR_WAS_STILL_DRAWING`, and the worker retries cleanup so the game's next resize call can proceed. During ejection, `PreUnhook` stops the worker and attempts both graphics drains. If either cannot confirm completion, it retains the session and its resources. The normal `FreeLibrary` path may still unload the DLL.
