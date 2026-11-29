# D3D12 frame capture

[The public D3D12 readback API](../../include/HydraHook/Engine/HydraHookD3D12Readback.h) reads the active back buffer of one swap chain on a single-node D3D12 device. The caller supplies the direct queue that owns the current buffer. HydraHook can provide the exact queue through `HydraHookEngineGetVerifiedD3D12CommandQueue` on supported builds or when it observed the association.

1. Call `HydraHookD3D12ReadbackCreate` while no submit or poll calls are active. The session allocates three readbacks, command allocators, and command lists for the supplied back-buffer description and queue. The session owns no swap chain.
2. Call `HydraHookD3D12ReadbackTrySubmit` in pre-present before any overlay draw, passing the current back-buffer resource. It checks the supplied queue against the session’s queue, records a copy, restores PRESENT, and signals its fence. It skips a busy ring without waiting for the GPU. The caller decides when to request each frame.
3. Call `HydraHookD3D12ReadbackTryReadLatest` on a consumer thread. It returns the newest completed frame in owned CPU memory and drops older completed frames. Release each result with `HydraHookD3D12ReadbackReleaseFrame`, even if the session has already been destroyed.
4. Quiesce both paths and call `HydraHookD3D12ReadbackDestroy` before resize or unload. After a timeout the session stays valid so the caller can finish draining it. A pre-resize callback can defer via `HydraHookEngineDeferD3D12Resize`.

The worker honors the D3D12 footprint row pitch and publishes tightly packed native rows in RGBA8 UNORM, BGRA8 UNORM, RGB10A2 UNORM, or RGBA16 FLOAT. The layout alone does not identify the swap chain’s color space. The diagnostic PPM quantizes RGB10A2 channels directly and treats RGBA16 FLOAT as linear, encoding to sRGB and clipping above SDR white. Accurate HDR conversion for the vision pipeline still requires color-space identification and validation. [D3D12 readback footprint](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-getcopyablefootprints)

Use `HydraHookD3D12ReadbackCreateRegion` when the consumer needs only part of the back buffer. Locksmith passes a rectangle that covers its calibrated plate and pick-counter probes. Frame dimensions and row pitch describe the rectangle. The consumer retains the rectangle origin for screen coordinates.

## Synthetic host

`HydraHookD3D12CaptureTests` creates a hidden window, a WARP device, and a flip-model swap chain on a known direct queue. It blocks GPU advancement with a queue fence while filling the ring, tests a timed-out close, and releases the gate only after the submissions return. Red and blue test bands at nonaligned pixel widths exercise row padding, color order, and orientation. A green draw submitted after capture verifies that a later overlay does not appear in the readback. The host also exercises repeated BGRA resize and restart, queue mismatch, a slow consumer, frame ownership after session destruction, and forced device removal. [D3D12 device removal](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device5-removedevice)

```powershell
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 "/t:tests\HydraHookD3D12CaptureTests"
bin\x64\HydraHookD3D12CaptureTests.exe
```

The synthetic host supplies a known presentation queue. HydraHook's fallback for attaching after swap-chain creation tracks the most recently seen direct queue on the device. Overlay integration needs a verified queue association and must quiesce both callbacks and drain the capture before resize or unhook.

## In-process diagnostic probe

The x64 `HydraHook-D3D12CaptureProbe.dll` test artifact attaches through HydraHook's D3D12 callbacks and writes a single `HydraHook-capture-<pid>.ppm` beside the DLL. It selects the foreground swap chain belonging to the process and requires an exact presentation queue from the swap chain, a recorded association, or the signature-matched DXGI getter. `HydraHook-LaunchCaptureProbe.exe` loads the probe at Gothic startup so it can observe that creation call. On DXGI builds outside the signature allowlist, a late attachment may have to wait for recreation or a `ResizeBuffers1` with a uniform presentation queue. The worker initializes and drains the capture and writes the CPU-owned frame. The pre-present callback submits only the copy. If the initial GPU drain times out, the hook defers resize and the worker retries cleanup.

Enter the lock screen. In a second PowerShell window in the same Windows session, use the PID printed by the launcher to signal the probe's event.

```powershell
$gamePid = [int](Read-Host 'Game process ID printed by the launcher')
$event = [System.Threading.EventWaitHandle]::OpenExisting("Local\HydraHook.Capture.$gamePid")
try { [void]$event.Set() } finally { $event.Dispose() }
```

Wait for `Capture probe wrote ... DXGI format ...` in `HydraHook.log` for this trigger. From the directory containing the probe DLL and Locksmith Lab, inspect the newly written PPM.

```powershell
.\HydraHook-LocksmithLab.exe --image ".\HydraHook-capture-$gamePid.ppm"
```

## Gothic VM result

The startup probe resolved the presentation queue and captured a 1920×1080 `DXGI_FORMAT_R10G10B10A2_UNORM` frame of the difficulty-4 chest lock. Locksmith Lab recovered `0 2 3 3 -3 1` in back-to-front order, with plate 6 selected. Both matched the supplied reference screenshot. The PPM SHA-256 is `5d179f27c7a6e0ba88e617aa2592c9942eaa0e56b1bf42a49c6e327e7f0f7a3f`.

After the test, HydraHook disabled its hooks and confirmed that all callbacks drained. The startup-loaded DLL remained mapped, and Gothic stayed on the lock screen. This verifies one in-process capture and callback detach on the VM. The subsequent [Locksmith overlay test](implementation-progress.md) used runtime injection, capture, ejection, and reinjection in the same Gothic session. [Capture probe CI run](https://github.com/nefarius/HydraHook/actions/runs/46217411474)
