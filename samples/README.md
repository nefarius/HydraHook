# Samples

The D3D12 OpenCV and Locksmith overlays log a `D3D12 overlay draws` summary every 256 recorded draw outcomes. Each uses four fenced frame slots so a busy slot does not block or require reusing GPU-owned resources.

| Counter | Meaning |
|---------|---------|
| `submitted` | Overlay commands were submitted and the completion fence was signaled |
| `gpu-busy` | The next frame slot was still in use by the GPU |
| `worker-busy` | The render callback could not acquire the worker's shared state lock |
| `inactive` | The overlay session was unavailable, uninitialized, or transitioning |
| `queue` | The sample could not confirm the expected presentation queue |
| `hidden` | The HUD was disabled or there was no current hint to draw |
| `graphics-error` | A graphics operation failed before a successful submission |
| `signal-failed` | The queue rejected the completion fence signal |

This folder contains sample libraries that demonstrate how to render custom content using HydraHook, along with their development tools.

## Available samples

| Sample | Description |
|--------|-------------|
| [HydraHook-Audio](HydraHook-Audio/) | WASAPI spectrum, waveform and stereo meters with optional gain, mute, limiter and Night Mode. F12 toggles the HUD; Shift+F12 opens controls and captures keyboard and mouse input until closed. Shift+F12 also releases input during a render stall. Controls take input only after a panel draw on the original presenter. Busy frames defer key releases. Unmatched releases go to the game. A game-owned release forwards its whole raw mouse report. The HUD identifies the metered stream and shows pending manual switches. The sample queries late-stream recovery by default on x64 AudioSes 10.0.26100.9756 and 10.0.26100.10248 and marks recovered streams on the HUD. Auto follows audible verified streams and falls back to the read-only process mix on Windows build 20348 or later. Rehooking restarts game mix capture. Manual streams have meter priority and support DSP. Reselecting or bypassing DSP resets compression. |
| [HydraHook-FPS](HydraHook-FPS/) | Compact counter showing average FPS and frame time, refreshed twice per second. F12 shows or hides it; Shift+F12 opens an ImGui menu for corner, scale, and visibility. Both shortcuts are configurable in `HydraHook-FPS.ini` |
| [HydraHook-ImGui](HydraHook-ImGui/) | ImGui overlay for DirectX 9, 10, 11, and DirectX 12 (x64 only). Mouse and keyboard go through a per-window procedure hook with pre-exit capture release and bounded shutdown/unhook waits (an unconfirmed wait leaves the engine context allocated); F12 shows and hides the overlay |
| [HydraHook-DirectXTK](HydraHook-DirectXTK/) | DirectX 11 text rendering using DirectXTK SpriteFont |
| [HydraHook-OpenCV](HydraHook-OpenCV/) | OpenCV perception pipeline with an ImGui overlay. D3D11 capture and its ImGui overlay support x86 and x64. D3D12 capture and its ImGui overlay support x64 only. State lives in the engine custom context, which is retained if an unhook wait is unconfirmed |
| [HydraHook-LocksmithLab](HydraHook-LocksmithLab/) | Offline solver lab that reads positions and the highlighted plate in the calibrated four- through seven-plate layouts and solves puzzles with a supplied action table |
| [HydraHook-Locksmith](HydraHook-Locksmith/) | x64 D3D12 overlay for calibrated Gothic 1 Remake locks. It uses a supplied action table or learns effects from observed taps when `Locksmith-profile.txt` is absent. During plate movement the panel retains progress and dims the arrow until fresh guidance arrives. Among routes with the fewest A/D moves, guidance minimizes W/S taps from the highlighted plate. The overlay can search the full seven-plate state space with all effects learned and distinguishes search limits from unreachable routes. After a pick breaks, the learner retains effects through plate resets and favors probes with room for linked pins to move. Pressing **R** resets the lock. It reopens unconfirmed moves only when the overlay shows **No new moves**. The learner skips moves that broke a pick at the same positions. A retry can still break a pick. With four dim difficulty icons, press the same auto or resume shortcut twice within five seconds while the game is focused and a fresh hint is visible. Manual lock controls, focus loss or leaving the lock cancel confirmation. Auto mode budgets plate moves and navigation separately |

Locksmith reads only the calibrated plate and pick-counter region during live capture, probing every two seconds until it recognizes a lock. The [performance audit](../docs/performance.md) describes the idle paths in Locksmith, OpenCV, ImGui, FPS, and DirectXTK.

Locksmith and OpenCV use the [public D3D12 readback API](../docs/locksmith/frame-capture.md), which is exercised by a synthetic WARP host. OpenCV polls HUD input so its DLL can be ejected and reloaded at runtime.

The D3D12 samples check the current back buffer’s queue before submitting work. If a swap chain uses multiple queues, a sample submits only on frames that match its initialized queue.

The shared ImGui and FPS host uses the public verified D3D12 queue accessor and skips frames when verification is unavailable. Locksmith uses the public APIs for verified lookup, resize deferral, and startup hook configuration.
