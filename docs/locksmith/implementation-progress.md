# Locksmith implementation progress

## Repository assessment

| Area | Source findings |
|---|---|
| D3D12 hooks and queue | The engine dispatches Present/Present1 and ResizeBuffers/ResizeBuffers1 callbacks. The public queue accessor returns an AddRef'd queue. Swap chains seen at creation get an exact association. Mid-process attachment falls back to the most recently observed direct queue for the same device. See [Game.cpp](../../src/HydraHook/Game/Game.cpp) and [HydraHookDirect3D12.h](../../include/HydraHook/Engine/HydraHookDirect3D12.h). |
| Existing capture | The [OpenCV sample](../../samples/HydraHook-OpenCV/Capture.cpp) supports D3D11 and D3D12. Its D3D12 callback copies the active back buffer before drawing its ImGui overlay. It publishes a readback with a fence value and the worker maps it with the footprint row pitch. Both back-buffer capture and overlay rendering reuse one command allocator. The modulo readback index is also independent of whether the worker still holds a mapping. These parts need separate CPU and GPU reuse protection for Locksmith. |
| Overlay and lifetime | The [ImGui sample](../../samples/HydraHook-ImGui/dllmain.cpp) shows RTV and descriptor setup, transitions to and from render-target state, resize cleanup, and GPU completion checks. The [OpenCV sample](../../samples/HydraHook-OpenCV/dllmain.cpp) shows pre/post-unhook registration and worker shutdown. [FPS](../../samples/HydraHook-FPS/) and [DirectXTK](../../samples/HydraHook-DirectXTK/) are references for host configuration and smaller overlay integrations. |
| Build | The solution uses static HydraHook linkage for the samples in the library configurations. The workflow builds native tests and WARP smoke tests in the core job, with ImGui and OpenCV sample builds in separate jobs. |

## D3D12 frame capture

The sample-level utility uses a three-slot readback ring and an explicitly supplied presentation queue. The synthetic WARP host checks capture ordering, channel and row order, skip behavior while the GPU is blocked, resize, and device removal. It exercises capture without an overlay or a game dependency. See the [frame capture implementation and lifecycle](frame-capture.md).

The synthetic host passed on Windows x64 and Win32, including blocked-queue submission, pre-overlay pixels, repeated resize, and forced device removal. Both local Locksmith recording regressions also passed. [Windows CI run](https://github.com/nefarius/HydraHook/actions/runs/46208484980)

The startup probe also captured and recognized a live difficulty-4 Gothic chest on the VM. It used the recorded presentation queue and the game's 1920×1080 RGB10A2 back buffer. Both native packed formats added for live validation passed the Windows WARP tests. [Gothic test details](frame-capture.md) · [Windows CI run](https://github.com/nefarius/HydraHook/actions/runs/46217411474)

## Gameplay and remaining work

One 1080p difficulty-3 door recording provided six-plate geometry and both directions for each of the six measured movements. The lab reads the positions and the current highlight from the pixels. It uses local brightness contrast around the holes and the blue-violet color of the highlighted plate. The detector uses the fixed visual layout in this clip and reads no localized text. It distinguishes an absent region, partially recognized geometry during animation, and a recognized geometry with unknown selection during a pick break. See the [mechanics investigation](puzzle-mechanics.md) and [fixture workflow](fixture-collection.md).

Solving a single screenshot in the lab requires an action table for that lock. The player successfully unlocked the fixture door using the 21-move sequence. An independent chest test using VM screenshots confirmed a 20-move solution and atomic rejection when a linked plate would cross its boundary. Both directions were measured for all six plates on the difficulty-4 chest, and the lab found and replayed a 19-move solution from its opening state.

The [overlay preview](../../samples/HydraHook-Locksmith/) samples the back buffer at 5 Hz. It checks for two matching readings before giving guidance, uses the measured action table for the loaded lock, and recalculates the next move after a stable change. The player supplies the inputs. On the Gothic VM, the runtime injector loaded the overlay on the open difficulty-4 chest. Ejection drained the hooks, removed the DLL from the process, and hid the overlay. Reinjection restored the first hint on the same lock screen. In the successful attempt, the overlay tracked the player's plate selection and logged every remaining count from 19 down to 1. The final D press on plate 6 opened the chest inventory, and the hint cleared. Live performance measurements remain open. [Windows CI run](https://github.com/nefarius/HydraHook/actions/runs/46219875726)

Without a profile file, the overlay records the effect of one foreground A or D tap at a time. It uses the same plate selection before and after the tap, skips a blocked probe at that position, and can suggest repositioning with observed moves. Solution hints use only effects measured on the current lock. This mode assumes the calibrated `-3` to `3` plate range and a goal of centered pins. The detector covers layouts with four through seven plates.

On the Gothic VM, the existing injector swapped the profiled overlay for the learner in the same game process. On a different difficulty-4 door, the learner measured 11 of 12 effects and then offered a 21-move solution. The log recorded every remaining count from 21 to 1, including a sequence alternating between plates 2 and 3. The final D tap on plate 6 opened the door and cleared the overlay. [Windows build](https://github.com/nefarius/HydraHook/actions/runs/46220991037)

On the reloaded difficulty-3 five-plate door, Ctrl+Shift+F8 started auto mode from zero learned effects. It measured all 10 effects, planned 18 solution moves, and opened the door after 69 total taps including plate selections and probes. Runtime injection kept the same game process. A separate regression covers Gothic closing the lock screen between captures after the final move. [Windows build used in the VM](https://github.com/nefarius/HydraHook/actions/runs/46223571997)

## Offline verification

- Built the standard-library solver tests and lab with GCC in C++23 mode and strict conversion warnings.
- Verified atomic linked moves, explicit same- and opposite-direction offsets, range checks, deterministic shortest-path selection, replay, cycle deduplication, cancellation, and distinct budget and unreachable outcomes.
- The synthetic lab fixture solved and replayed in five moves after discovering 56 states. Checked malformed input, duplicate action labels, an unreachable goal, and a solved CRLF input.
- Added the lab and solver tests to the Debug_LIB and Release_LIB solution configurations for Win32 and x64. The Release_LIB builds and fixture tests passed with MSVC on both architectures, and the existing samples built successfully. [Windows CI run](https://github.com/nefarius/HydraHook/actions/runs/46203745030)

## Recorded fixture verification

- The local regression matched 34 labeled frames, including 12 action deltas and four negative or ambiguous frames. It found and replayed the 21-move solution for the opening frame using the observed action table.
- The unlock regression matched six frames across the final move, centered pins, and disappearance of the lock interface. With the recorded action table, the lab reports one move before completion and zero moves after all pins center and the highlight disappears.
- Native tests cover a blank frame, truncated buffer, partial geometry, missing selection, and padded rows. CI also checks the 21-move solution from the transcribed puzzle.
- The current calibration passed on the 1920×1080 door and difficulty-3 chest. The chest test matched eight solution checkpoints and rejected the inventory view after unlock. Recognition across other plate layouts, render settings, resolutions, and locales remains untested. The lab accepts Windows image files through WIC and binary RGB PPM for portable testing.
