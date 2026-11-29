# D3D12 frame capture

[The sample utility](../../samples/common/D3D12FrameCapture.h) reads the active back buffer of one D3D12 swap chain. It depends on D3D12 and DXGI. The caller supplies the direct queue that owns presentation for the swap chain. A queue on the same device is insufficient to establish ordering. The utility validates device identity and supports single-node devices.

## Submission and consumption

1. Initialize on a lifecycle path with both producer and consumer idle. The utility allocates three readback buffers, command allocators, and command lists for the current back-buffer description.
2. In pre-present, after the game puts its active back buffer into PRESENT state, call `TryCapture` before submitting any overlay draw. The utility records PRESENT → COPY_SOURCE, copies the active subresource into a readback buffer, restores PRESENT, and signals a fence on the presentation queue. It skips a busy ring and uses a try-lock to skip contention with the consumer. It performs no CPU fence wait.
3. On a worker, poll `TryReadLatest`. Once the fence has reached a slot, the worker copies out its pixels and frees that slot and any older completed slots. The returned frame owns its data and can outlive the utility. The utility retains the source buffer through GPU completion, and each slot remains reserved until the worker releases it.
4. Stop producer and consumer calls before `Close` on a lifecycle thread. Close discards pending results, waits up to the supplied timeout for submitted copies, and releases the swap-chain references needed for resize. After a successful resize or rehook, initialize again. If close fails, keep callbacks stopped and retry before resizing or unloading. A confirmed device removal also allows release. If destruction follows an unconfirmed drain, the destructor attempts bounded cleanup and retains potentially GPU-owned resources until process exit if that attempt fails.

`TryCapture` and `TryReadLatest` return `S_OK` for a submission or a delivered frame, `S_FALSE` when they have no work to report, and a failing HRESULT for errors. With `OnDemand`, `RequestCapture` provides a coalesced one-shot capture. `Periodic` defaults to 200 ms and accepts explicit demand between scheduled captures. `Disabled` pauses new submissions. A busy slot preserves a request for a later callback. A successful close clears outstanding requests. Frame IDs advance across reinitialization of the same utility object. Capture timestamps use the monotonic clock.

The worker honors the D3D12 footprint row pitch and publishes tightly packed native rows in RGBA8 UNORM, BGRA8 UNORM, RGB10A2 UNORM, or RGBA16 FLOAT. The layout alone does not identify the swap chain’s color space. The diagnostic PPM quantizes RGB10A2 channels directly and treats RGBA16 FLOAT as linear, encoding to sRGB and clipping above SDR white. Accurate HDR conversion for the vision pipeline still requires color-space identification and validation. [D3D12 readback footprint](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-getcopyablefootprints)

## Synthetic host

`HydraHookD3D12CaptureTests` creates a hidden window, a WARP device, and a flip-model swap chain on a known direct queue. It blocks GPU advancement with a queue fence while filling the ring, tests a timed-out close, and releases the gate only after the submissions return. Red and blue test bands at nonaligned pixel widths exercise row padding, color order, and orientation. A green draw submitted after capture verifies that a later overlay does not appear in the readback. The host also exercises repeated BGRA resize and restart, one-shot and periodic controls, and forced device removal. [D3D12 device removal](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device5-removedevice)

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
