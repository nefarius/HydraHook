# Locksmith implementation progress

## Repository assessment

| Area | Source findings |
|---|---|
| D3D12 hooks and queue | The engine dispatches Present/Present1 and ResizeBuffers/ResizeBuffers1 callbacks. The public queue accessor returns an AddRef'd queue. Swap chains seen at creation get an exact association. Mid-process attachment falls back to the most recently observed direct queue for the same device. See [Game.cpp](../../src/HydraHook/Game/Game.cpp) and [HydraHookDirect3D12.h](../../include/HydraHook/Engine/HydraHookDirect3D12.h). |
| Existing capture | The [OpenCV sample](../../samples/HydraHook-OpenCV/Capture.cpp) supports D3D11 and D3D12. Its D3D12 callback copies the active back buffer before drawing its ImGui overlay. It publishes a readback with a fence value and the worker maps it with the footprint row pitch. Both back-buffer capture and overlay rendering reuse one command allocator. The modulo readback index is also independent of whether the worker still holds a mapping. These parts need separate CPU and GPU reuse protection for Locksmith. |
| Overlay and lifetime | The [ImGui sample](../../samples/HydraHook-ImGui/dllmain.cpp) shows RTV and descriptor setup, transitions to and from render-target state, resize cleanup, and GPU completion checks. The [OpenCV sample](../../samples/HydraHook-OpenCV/dllmain.cpp) shows pre/post-unhook registration and worker shutdown. [FPS](../../samples/HydraHook-FPS/) and [DirectXTK](../../samples/HydraHook-DirectXTK/) are references for host configuration and smaller overlay integrations. |
| Build | The solution uses static HydraHook linkage for the samples in the library configurations. The workflow builds native tests and WARP smoke tests in the core job, with ImGui and OpenCV sample builds in separate jobs. |

## Proposed frame capture

Use a sample-level D3D12 utility taking an explicitly selected swap chain and its queue. Start with a synthetic host that supplies a known queue. Validate the present queue association in Gothic before relying on the existing mid-process fallback. A direct queue on the same device does not establish GPU ordering relative to the presentation queue. Multiple direct queues, changes to present queues at ResizeBuffers1, and queue identity across reinjection are live validation cases. If live validation shows that the accessor cannot distinguish the queues, describe the gap and compatibility effects before proposing a core change.

Submit the copy in pre-present, before submitting the overlay, with PRESENT → COPY_SOURCE → PRESENT transitions. Each slot owns its allocator, command list, readback resource, and completion fence value. Reuse requires both GPU completion and CPU release. Drop the capture when all slots are occupied. The worker can copy rows into owned CPU pixels and hand back the slot before vision begins. Track the generation on resize, chain change, shutdown, and device removal so old frames and results can be discarded.

Use a bounded pool and start at 5 Hz, with disabled, one-shot and on-demand modes. Use the actual back-buffer description and D3D12 footprint. Verify both RGBA8 and BGRA8 using asymmetric color and orientation fixtures. Treat HDR10 and scRGB as distinct input formats requiring conversion and color validation. Keep resize and shutdown cleanup outside pre-present, release references that block resize, and keep in-flight resources alive until completion or confirmed device removal. Investigate signal failure separately from ordinary device loss.

## Gameplay and remaining work

One 1080p difficulty-3 door recording provided six-plate geometry and both directions for each of the six measured movements. The lab reads the positions and the current highlight from the pixels. It uses local brightness contrast around the holes and the blue-violet color of the highlighted plate. The detector uses the fixed visual layout in this clip and reads no localized text. It distinguishes an absent region, partially recognized geometry during animation, and a recognized geometry with unknown selection during a pick break. See the [mechanics investigation](puzzle-mechanics.md) and [fixture workflow](fixture-collection.md).

Solving a screenshot requires explicitly supplying the action table for that door. A single frame supplies the positions and selection, and it cannot independently validate the supplied topology. The player successfully unlocked the fixture door using the 21-move sequence. The next gameplay checks are a move where the selected plate has room but a linked plate is at its boundary, and an independent recording that tests calibration across locks. The capture utility, synthetic D3D12 host verification, live overlay, and measurements at 2, 5, and 10 Hz remain pending. Live guidance will need stable state detection across consecutive frames and a way to characterize or validate the lock's action table from observed movement.

## Offline verification

- Built the standard-library solver tests and lab with GCC in C++23 mode and strict conversion warnings.
- Verified atomic linked moves, explicit same- and opposite-direction offsets, range checks, deterministic shortest-path selection, replay, cycle deduplication, cancellation, and distinct budget and unreachable outcomes.
- The synthetic lab fixture solved and replayed in five moves after discovering 56 states. Checked malformed input, duplicate action labels, an unreachable goal, and a solved CRLF input.
- Added the lab and solver tests to the Debug_LIB and Release_LIB solution configurations for Win32 and x64. The Release_LIB builds and fixture tests passed with MSVC on both architectures, and the existing samples built successfully. [Windows CI run](https://github.com/nefarius/HydraHook/actions/runs/46203745030)

## Recorded fixture verification

- The local regression matched 34 labeled frames, including 12 action deltas and four negative or ambiguous frames. It found and replayed the 21-move solution for the opening frame using the observed action table.
- The unlock regression matched six frames across the final move, centered pins, and disappearance of the lock interface. With the recorded action table, the lab reports one move before completion and zero moves after all pins center and the highlight disappears.
- Native tests cover a blank frame, truncated buffer, partial geometry, missing selection, and padded rows. CI also checks the 21-move solution from the transcribed puzzle.
- The current calibration covers one 1920×1080 recording. Recognition across other locks, render settings, resolutions, and locales remains untested. The lab accepts Windows image files through WIC and binary RGB PPM for portable testing.
