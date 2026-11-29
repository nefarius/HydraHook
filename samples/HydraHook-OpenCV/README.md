# HydraHook-OpenCV

D3D12 overlay submissions use separate fenced frame slots. Readback worker contention can skip capture without dropping the HUD draw. The `OpenCV D3D12 overlay draws` log line reports [submission and skip counts](../README.md#samples) every 256 recorded outcomes.

Direct3D 11 and Direct3D 12 sample that reads the back buffer asynchronously and runs an OpenCV perception pipeline.

## About

> [!CAUTION]
> This sample is still rough around the edges and has not been tested with many games. Use it on games you own.

The sample copies D3D11 frames through staging textures. On D3D12 it uses the [public readback API](../../docs/locksmith/frame-capture.md) to submit copies before drawing, then polls and converts the completed frames on its worker. The worker allocates readback sessions from a buffer description and retries temporary allocation failures. D3D12 work is submitted only when the current buffer’s presentation queue is verified. The worker:

- detects features with ORB
- tracks them with Lucas-Kanade optical flow
- estimates motion with a RANSAC essential matrix and recovers a pose trail

An ImGui debug HUD draws the trail and feature counts. Press `F12` to toggle it. The HUD keeps enough width for its title and polls the primary mouse button while the game is foreground to support dragging and collapsing the window. Perception runs on the sample's joinable worker with OpenCV's internal parallelism disabled so its scheduler releases no work after unload. The D3D12 hook and ImGui overlay are x64-only. D3D11 works on x86 and x64.

Sample state (capture resources, worker thread, perception pipeline, `F12` toggle) lives in the engine's custom context memory. It is constructed on the first announced D3D11 or D3D12 renderer (later announcements reuse it) and destroyed in `EvtHydraHookGamePostUnhook` after the worker is stopped. The context and its resources are retained if the engine's callback drain times out or the D3D12 GPU wait fails. After a rehook, the next setup attempts to release the leftover resources and restarts the worker in the same context only if that cleanup succeeds (the context is never destroyed while callbacks are live). If cleanup fails, later Presents do not retry setup. Another unhook and rehook is required for a new attempt. The engine frees the memory on destroy without running the destructor.

## Building

1. Initialize submodules with `git submodule update --init --recursive`, then run `prepare-deps.bat` from the repository root so vcpkg installs `opencv4`. The [root build steps](../../README.md#build-steps) cover the same prerequisite.
2. Build `Release_LIB` (or `Release` of this project against the static library). The DLL is `bin\x64\HydraHook-OpenCV.dll` or `bin\x86\HydraHook-OpenCV.dll`.
3. Inject that DLL into a D3D11 or D3D12 process. Use the x64 build for D3D12.
