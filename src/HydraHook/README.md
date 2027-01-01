# HydraHook Internals

Developer-focused documentation for the HydraHook library. This document explains the architecture, components, and extension points for developers working on or integrating with HydraHook.

## Reference build

Doxygen 1.18.0 builds this document into the same HTML reference as the public headers and the C++ engine sources. The sidebar theme is Doxygen Awesome 2.5.0 (`docs/doxygen-awesome/`, MIT).

```text
doxygen Doxyfile
```

Open `docs/html/index.html`. Generated HTML is not committed. The class index is the C++ navigation, and source links are generated for the public headers and the engine. Mermaid diagrams render client-side from a pinned jsDelivr Mermaid release.

Published reference: <https://nefarius.github.io/HydraHook/>

`.github/workflows/docs.yml` runs the `Doxygen` check on pull requests and on pushes to `master`, including Markdown-only changes. Pull requests upload `docs/html`. Pushes to `master` publish that same output to GitHub Pages.

## Overview and Purpose

**HydraHook** is a Windows DLL that hooks Direct3D (9, 10, 11, 12) and Core Audio APIs in host processes. It is designed for injection into games and applications to intercept the render and audio pipelines.

**Typical use cases:**
- Overlays (e.g., ImGui-based UIs)
- Mods and enhancements
- Debugging and profiling tools
- Capture and recording utilities

**Design:**
- C API surface for host integration
- Microsoft Detours for function interception
- Configurable per-API enablement via `HYDRAHOOK_ENGINE_CONFIG`
- Pre/post callbacks for each hooked API

## Architecture

```mermaid
flowchart TB
    subgraph Host [Host Process]
        DllMain[DllMain DLL_PROCESS_ATTACH]
        EngineCreate[HydraHookEngineCreate]
    end

    subgraph Engine [Engine]
        EngineThread[Worker Thread]
        HostInstances[g_EngineHostInstances map]
    end

    subgraph Hooks [Hook Installation]
        ExitHook[ExitProcess / PostQuitMessage / FreeLibrary]
        D3DHooks[D3D9/10/11/12 Hooks]
        AudioHooks[Core Audio Hooks]
    end

    subgraph Callbacks [Callback Flow]
        HostConfig[Host Config]
        HookLambdas[Hook Lambdas]
        HostCallbacks[Host Callbacks]
    end

    DllMain --> EngineCreate
    EngineCreate --> HostInstances
    EngineCreate --> EngineThread
    EngineThread --> ExitHook
    EngineThread --> D3DHooks
    EngineThread --> AudioHooks
    HostConfig --> EngineThread
    HookLambdas --> HostCallbacks
```

1. Host process loads HydraHook DLL (typically via injection).
2. `HydraHookEngineCreate` spawns a worker thread and registers the engine in `g_EngineHostInstances`.
3. Worker thread installs `ExitProcess`, `PostQuitMessage`, and `FreeLibrary` hooks for graceful shutdown, then D3D and Core Audio hooks based on config.
4. When the host calls hooked APIs, Detours redirects to hook lambdas, which invoke host callbacks before/after the original function.

## Directory Layout

| Path | Purpose |
|------|---------|
| `Engine.cpp` / `Engine.h` | Engine lifecycle, HMODULE mapping, logging, custom context, C API implementation |
| `Game/Game.cpp` / `Game.h` | Main hook worker thread, hook installation, shutdown handling |
| `Game/Shutdown.h` | `ShutdownOrigin` enum, `PerformShutdownCleanup` for consolidated pre-exit handling |
| `Game/Hook/` | Per-API vtable probing and hook targets (Direct3D9, Direct3D9Ex, Direct3D10/11/12, DXGI, AudioRenderClient) |
| `Utils/Hook.h` | Detours wrapper template (stdcall/cdecl, apply/remove/call_orig) |
| `Utils/Global.h` | `expand_environment_variables`, `process_name` |
| `CrashHandler.cpp` / `CrashHandler.h` | Ref-counted crash handler (SetUnhandledExceptionFilter, terminate, invalid_parameter, purecall); per-thread SEH translator |
| `Exceptions.hpp` | DetourException, ModuleNotFoundException, ARCException, etc. |

## Core Components

### Engine

**Files:** [Engine.cpp](Engine.cpp), [Engine.h](Engine.h)

- **`g_EngineHostInstances`**: A `SRWLOCK`-guarded vector of `HMODULE`/`PHYDRAHOOK_ENGINE` pairs. Shared lock for D3D9/D3D10 handle lookups, exclusive or try-exclusive for create/destroy. The table can hold more than one engine, but Detours hooks, `HookActivityTracker`, and the `HYDRAHOOK` spdlog logger are process-wide. One active hook worker per process is the supported case.
- **Engine creation**: `GetModuleHandleEx` with `GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT` (the host DLL refcount is not incremented), `new HYDRAHOOK_ENGINE`, spdlog setup (`Logging.IsEnabled == FALSE` uses a null sink at level `off` and does not open a file), `CreateEvent` for cancellation, `CreateThread` for `HydraHookMainThread`.
- **Logging**: Create installs a synchronous `"HYDRAHOOK"` logger (DllMain-safe). The worker then swaps in a HydraHook-owned `spdlog::async_logger` (4096-entry queue, one thread, `overrun_oldest`) on the same sink and restores the sync logger before the worker exits so the async pool never joins under the loader lock. Host `HydraHookEngineLog*` calls short-circuit on disabled logging, format into a 512-byte stack buffer, and take a shared `SRWLOCK` only to read the cached host logger. Crash dumps log through a temporary synchronous logger over the same sinks.
- **Engine configuration** starts with a byte count set by `HYDRAHOOK_ENGINE_CONFIG_INIT`. Creation rejects short configs, accepts larger configs, and copies the fields this engine understands. Earlier clients must rebuild for this layout. `Shutdown.DisableThreadQuitMonitoring` opts out of `PostQuitMessage` monitoring while keeping the exit and unload hooks active.
- **Engine struct fields**: `CrashHandlerInstalled`, `ShutdownCleanupDone`, `FreeLibraryHookActive` track shutdown state. `HookActivityTracker` provides lock-free in-flight callback counting for safe DLL unload; `s_active` and `s_shutting_down` sit on separate cache lines.
- **Custom context**: `HydraHookEngineAllocCustomContext` allocates host-owned memory accessible from all event callbacks via `Extension->Context` or `HydraHookEngineGetCustomContext`.
- **Per-API callback tables**: `EventsD3D9`, `EventsD3D10`, `EventsD3D11`, `EventsD3D12`, `EventsARC` hold function pointers for pre/post hooks.

### Main Thread

**Files:** [Game/Game.cpp](Game/Game.cpp), [Game/Game.h](Game/Game.h)

- **`HydraHookMainThread`**: Entry point for the worker thread. Receives `PHYDRAHOOK_ENGINE` as `LPVOID`.
- **Flow**: Enable async logging -> Install ExitProcess/PostQuitMessage/FreeLibrary hooks -> Install D3D/Audio hooks (based on config) -> `WaitForSingleObject(EngineCancellationEvent)` -> Remove hooks -> Restore the sync logger and join the async pool -> exit according to the shutdown origin.
- **DXGI (D3D10/11/12)**: D3D10, D3D11, and D3D12 share the same `dxgi.dll` `IDXGISwapChain` implementation. The worker probes D3D12 -> D3D11 -> D3D10 until the shared vtable addresses are resolved, installs one Detours hook per vtable slot (`Present`, `ResizeTarget`, `ResizeBuffers`, plus `IDXGISwapChain1::Present1` and `IDXGISwapChain3::ResizeBuffers1` when exposed), and dispatches per call via `chain->GetDevice(...)`. `Present`/`Present1` probe the already-detected `GameVersion` first and fall back only on mismatch. Hooks are detached in reverse (LIFO) installation order on shutdown.
- **D3D12**: Three sources for `ID3D12CommandQueue`:
  - **Early injection**: Hook `IDXGIFactory::CreateSwapChain` and `CreateSwapChainForHwnd` before the D3D12 probe (suppressing capture on the worker thread during its own temporary probes so concurrent game swap chains are still captured); `pDevice` is the command queue.
  - **Verified late lookup**. On x64 DXGI binaries matched by the loaded module’s CodeView PDB signature, the engine queries the private swap-chain interface for the current back buffer’s direct queue. The CodeView result is cached per worker run. The built-in signatures cover x64 builds `26100.9818` and `26100.10248`. Each signature has its own verified getter RVA. A signed compatibility catalog can add a newer signature without rebuilding HydraHook.
  - **Device-scoped fallback**. Hook `ID3D12CommandQueue::ExecuteCommandLists`; capture `D3D12_COMMAND_LIST_TYPE_DIRECT` device->queue mapping at runtime. The last observed direct queue is a lock-free skip, COM `Release()` happens outside the map `SRWLOCK`, and `ScopedSuppressD3D12QueueCapture` hides the session’s own `ExecuteCommandLists`.

`HydraHookD3D12ReadbackCreateRegion` limits a session to a source rectangle and returns tightly packed pixels for that rectangle. Submission still takes the full back buffer and its verified queue. See [Present-path performance](https://github.com/nefarius/HydraHook/blob/master/docs/performance.md) for the measured Gothic baseline and other hot paths.

The optional [D3D12 readback API](../../include/HydraHook/Engine/HydraHookD3D12Readback.h) binds an opaque session to a buffer description and a direct queue. It retains submitted buffers until their GPU copies complete and does not own a swap chain. Pre-present submits without waiting; older completed ring slots can be reclaimed on the next submit, while the newest completed frame stays available for `TryReadLatest`. `TryReadLatest` copies off the session mutex into a recycled CPU pixel buffer. A worker polls and owns each CPU frame until release, including after `HydraHookD3D12ReadbackDestroy`. Teardown waits on a Win32 fence event, then drains any in-flight CPU copy, before releasing swap-chain resources.

### Hook Template

**File:** [Utils/Hook.h](Utils/Hook.h)

- **`Hook<CallConvention, retn, args...>`**: RAII wrapper over Microsoft Detours.
- **Methods**: `apply(target, detour)`, `remove()`, `call_orig(...)`.
- **Transaction management**: `DetourTransactionBegin` / `DetourUpdateThread` / `DetourAttach` / `DetourTransactionCommit` (or `Abort` on failure).
- **Calling conventions**: `CallConvention::stdcall_t` and `CallConvention::cdecl_t`.

### Vtable Probers

**Directory:** [Game/Hook/](Game/Hook/)

- **D3D9Ex**: Creates a temporary hidden window via `Window`, loads `d3d9.dll`, calls `Direct3DCreate9Ex` -> `CreateDeviceEx` -> extracts vtable from the device. Used for both D3D9 and D3D9Ex hooks.
- **D3D10/11/12**: Check for already-loaded DXGI/D3D runtime DLLs via `GetModuleHandle` (they do not call `LoadLibrary`), then create a temporary factory/device/swap chain to extract the swap-chain vtable. If a runtime DLL such as `d3d12.dll` is not loaded in the process, its prober exits before any device creation attempt. Once the runtime DLL is available, the D3D11 and D3D12 probers try a hardware device and fall back to WARP when no usable hardware adapter exists. `IDXGISwapChain::Present` lives in `dxgi.dll`, so one hook per vtable slot covers D3D10, D3D11, and D3D12.
- **DXGI**: [DXGI.h](Game/Hook/DXGI.h) defines vtable indices (e.g. `Present = 8`, `ResizeBuffers = 13`, `ResizeTarget = 14`, `IDXGISwapChain1::Present1 = 22`, `IDXGISwapChain3::ResizeBuffers1 = 37`).
- **AudioRenderClient**: Uses MMDevice API (`IMMDeviceEnumerator` -> `IMMDevice` -> `IAudioClient` -> `IAudioRenderClient`) to obtain the vtable. Swap-chain probers fall back from `IDXGISwapChain3` to `IDXGISwapChain1` to `IDXGISwapChain` so `Present1` is still captured when `IDXGISwapChain3` is absent.

### Process audio capture

Call `HydraHookProcessAudioStart` outside DllMain to capture the current process and its descendants on Windows build 20348 or later. This standalone API needs no engine instance. A worker activates WASAPI process loopback asynchronously and queues up to 16,384 stereo PCM16 frames at 48 kHz. One consumer polls `HydraHookProcessAudioRead` with a frame array. S_FALSE means empty or pending, S_OK supplies frames, and a failure HRESULT reports a terminal error. A full queue discards new frames and increments the drop counter. To signal cancellation during a read, call `HydraHookProcessAudioRequestStop`. This leaves the handle valid. After the last read and cancellation request return, call `HydraHookProcessAudioStop` once. It signals cancellation immediately. The worker releases the activation operation and waits for Windows to release the completion handler before dropping its module reference, including during early stop. A non-worker thread releasing the handler holds a separate module reference until thread exit. Sessions on the same thread share this reference. A threadpool wait releases it after the wait callback returns. If the wait cannot be armed, the module stays loaded for safety. Capture is read-only and independent of render-client format tracking.

### Core Audio stream lifetime

Render buffer hooks install before optional format tracking. If tracking fails, existing callbacks remain available. The optional packet recovery path has its own build and layout checks. `GetService` installs last so partial tracking cannot publish exact formats.

The engine assigns a packet ID on successful nonempty acquisition and consumes it on release, even if callback dispatch skips either call. WASAPI requires both calls on the same thread. Up to 32 outstanding clients per thread are tracked; overflow returns ID zero. Match the nonzero `PacketId` and `StreamId` from post-acquisition and pre-release before accessing a borrowed buffer. The audio tests cover skipped callbacks and live ID pairing.

`CoreAudio.HookCoreAudio` enables WASAPI probing. The worker balances COM initialization and releases the mix format even if probing fails. Successful `IAudioClient::Initialize` and, where available, `IAudioClient3::InitializeSharedAudioStream` calls associate the parsed format with the client's COM identity. `GetService` associates that snapshot with the render client. Each table holds 128 entries and retains no COM references. A new initialization gets a new stream ID. Unhook clears associations after callbacks drain.

Initialize `HYDRAHOOK_ARC_FORMAT` with `HYDRAHOOK_ARC_FORMAT_INIT`. `HydraHookEngineGetARCFormat` uses a nonblocking lookup. Only a successful result with `IsExact` permits interpreting sample bytes. A missing, unsupported or evicted stream can return the default endpoint mix for display only. A busy or unavailable lookup returns `FALSE`.

`HydraHookEngineGetARCFormatWithRecovery` is an additive query. It preserves tracked formats and the display-only fallback. Only a successful nonempty post-GetBuffer or paired pre-ReleaseBuffer for the supplied client can recover an otherwise unknown layout. When `Recovered` is true, `IsExact` describes the sample representation. Windows can expand a plain descriptor to WAVEFORMATEXTENSIBLE and add internal stream flags. `StreamFlags` is zero because the original flags are unavailable. The legacy query never exposes recovered records.

Built-in AudioSes matches take precedence. On an unknown x64 build a background reader checks the local AudioSes catalog using the same fixed-volume, reparse-point, PE and pinned Authenticode checks as DXGI. A single read-only `.hhcat` record contains `HHA1` followed by the 68-byte little-endian AudioSesBuild. The reader publishes a matching descriptor under the format lock only for the current hook generation. Pending, missing, mismatched and untrusted entries leave existing streams on the display-only fallback. Audio callbacks never perform file or signature checks.

The worker checks the system AudioSes image, mapped size, CodeView GUID and age, and both render methods before enabling recovery. It selects one immutable [build descriptor](Game/ArcBuild.h) under the existing format tracking lifecycle. Ambiguous or missing matches disable recovery. The verified table covers x64 AudioSes.dll 10.0.26100.9756 and 10.0.26100.10248. Each packet query checks the render and parent vtables and reads the render service’s own format copy. Only shared mono or stereo at 44.1 or 48 kHz with the expected speaker masks and PCM16/24/32, 24 valid bits in PCM32, or Float32 is eligible. No private getter is called. The 128-entry table reuses a generation only while the render address, nonzero client activity GUID and layout agree. Both callbacks must match stream and packet IDs. No COM reference or borrowed format pointer survives the callback. Unverified packets must pass through unchanged.

Register ARC callbacks after constructing the custom context. Registration publishes the table and context together; register again after replacing the context. Buffer callbacks skip a contended snapshot. Freeing or replacing a context in use by ARC returns `HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE`. `HydraHookEngineGetARCCallResult` accepts only the current thread's active ARC post extension. Check the HRESULT before reading `GetBuffer` output, and finish using the buffer before the original `ReleaseBuffer`.

### DXGI compatibility catalog

A catalog file authorizes one x64 DXGI CodeView GUID and age and one getter RVA. HydraHook reads `%LOCALAPPDATA%\HydraHook\HydraHookDxgiCatalog.dll` asynchronously when D3D12 hooks are enabled, starting after factory capture is installed. Recorded and built-in associations are available while verification is pending. Hook startup and teardown proceed without waiting for the optional read. A pending read retains a module reference until it completes. The path must be on a fixed local volume with no reparse points. It reads the PE as data, validates Authenticode with cached trust information, and checks the signer's public key against the key pinned from the HydraHook release. Built-in entries take precedence. The external entry is used only when its CodeView record matches the loaded DXGI image and the corresponding COM vtable slot contains exactly the configured address. A missing, unusable, or unrelated catalog leaves the existing queue resolution paths available.

Download the asset for your DXGI CodeView identity from the [DXGI catalog release](https://github.com/nefarius/HydraHook/releases/tag/dxgi-catalog). Asset names use `HydraHookDxgi-<GUID without hyphens>-<age>-<signing key SHA-256>.dll`. Select the asset for your engine’s trusted key and install it under the fixed name above. To refresh, replace that file and rehook or reload HydraHook. The engine performs no network request for catalog updates. A publisher key rotation requires an engine update before it can consume catalogs signed with the replacement key.

To publish an entry, derive the getter RVA from the matching Microsoft PDB, then dispatch the **Publish verified DXGI or AudioSes catalog entry** workflow on master with its GUID, age, and RVA. Choose the hosted runner when its DXGI matches or use a trusted Windows x64 runner labeled `hydrahook-dxgi-catalog` with that exact build. The workflow compares the loaded DXGI CodeView identity and verifies both queue identities before signing. It then verifies the signed file with the same trust check as the engine and compares its payload to the tested candidate before uploading it. Existing assets are retained by CodeView identity and signing key. After a key rotation, the normal workflow can publish the same DXGI entry for the new engine pin while preserving the original asset for older engines. The dedicated verifier job receives no signing credentials.

## Hooking Flow (Per Frame)

For a typical `IDXGISwapChain::Present` hook:

1. Host calls `IDXGISwapChain::Present`.
2. Detour redirects execution to the hook lambda.
3. **First call only** (`ResettableOnce`, shared by `Present` and `Present1` for the same API): Store the swap chain or device, set `GameVersion`, invoke `EvtHydraHookGameHooked`.
4. **Pre-callback** (if set): `EvtHydraHookD3D11PrePresent` with `HYDRAHOOK_EVT_PRE_EXTENSION` (engine handle, custom context).
5. **Original call**: `swapChainPresentHook.call_orig(chain, SyncInterval, Flags)`.
6. **Post-callback** (if set): `EvtHydraHookD3D11PostPresent` with `HYDRAHOOK_EVT_POST_EXTENSION`.
7. Return result to host.

## Shutdown Handling

To avoid DLL unload races and loader-lock issues, HydraHook hooks `ExitProcess`, `PostQuitMessage`, and `FreeLibrary`:

- **Shutdown.h**: `PerformShutdownCleanup(engine, ShutdownOrigin)` consolidates pre-exit handling. `ShutdownOrigin` can be `ExitProcessHook`, `PostQuitMessageHook`, `FreeLibraryHook`, `DllMainProcessDetach`, or `ManualUnhook`.
- **On trigger** (ExitProcess/PostQuitMessage/FreeLibrary): `EvtHydraHookGamePreExit` -> `SetEvent(EngineCancellationEvent)` -> `WaitForSingleObject(EngineThread, 6500)` so the wait outlasts the 5000 ms callback drain. `FreeLibrary` then detaches its own hook before `FreeLibraryAndExitThread`.
- The statically linked startup capture probe opts out of monitoring `PostQuitMessage` because a startup splash thread can post `WM_QUIT` while the game continues. It retains process-exit and explicit-unload cleanup. The worker enables thread-quit monitoring only when the status view, rehook event, thread-pool wait and explicit unload hook are available. Otherwise a splash thread can quit without stopping the engine. A monitored quit suppresses new callbacks and the worker checks the shutdown flag between probes and before installing each graphics or audio hook.
- **On FreeLibrary** (host-initiated unload): The hook finds the registered engine by module handle and waits for the worker. If the worker or a callback is still active, or teardown detects lock contention, it returns `FALSE` with `ERROR_BUSY`. The module and interception stay available for a retry. After the worker and callbacks have drained, the hook removes itself and destroys the engine before calling `FreeLibraryAndExitThread(hLibModule, TRUE)`. The detach callback then finds no engine to clean up under the loader lock.
- **On DllMainProcessDetach**: No user callbacks; uses `remove_nothrow` to avoid loader-lock deadlocks. The wait is zero, and `HydraHookEngineDestroy` does not block on the lifecycle lock. It frees the engine only after the worker has exited, `HookActivityTracker::shutdown()` has run, a current drain finds no in-flight callbacks, and the rehook wait is not queued or running. A rehook that replaced the worker also keeps the engine. Otherwise it returns `HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE`, keeps the engine, pins the worker's module with `GET_MODULE_HANDLE_EX_FLAG_PIN`, and suppresses `~Hook()` so CRT teardown after `DllMain` does not detach while that worker is still running. A detach caller cannot retry once the loader would have unmapped that module. The host-instance `SRWLOCK` is taken with `TryAcquireSRWLockExclusive`. Destroy never joins the async log thread pool under the loader lock; the worker does that before `ExitThread`.
- **On ManualUnhook** (`HydraHookEngineUnhook`): `PerformShutdownCleanup` skips `EvtHydraHookGamePreExit`, sets `SkipDllUnloadOnExit`, signals the worker, and waits up to 8000 ms. The worker removes every hook (including `ExitProcess`/`PostQuitMessage`/`FreeLibrary`) with `remove_nothrow`, drains, runs the unhook callbacks, and exits with `ExitThread` so the DLL stays loaded.
- **Main thread**: Wakes from `WaitForSingleObject`, invokes `EvtHydraHookGamePreUnhook`, removes render and audio hooks and invokes `EvtHydraHookGamePostUnhook`. The worker exits via `ExitThread` for manual unhook, thread quit and explicit unload. Process exit uses `FreeLibraryAndExitThread`.

## Unhook and Rehook

`HydraHookEngineUnhook(Engine)` and `HydraHookEngineRehook(Engine)` run a hook, unhook, rehook cycle in one loaded DLL. Neither may be called under the loader lock, from a hook callback, or from the worker thread.

- **Unhook**: runs the ManualUnhook shutdown above and never calls `TerminateThread`. It waits for the worker to exit (also when another shutdown path already claimed cleanup) and for in-flight callbacks to drain; if either fails it returns `HYDRAHOOK_ERROR_UNHOOK_INCOMPLETE` and keeps the worker handle and state so it can be retried. On success it closes the worker handle and clears the render pipeline pointers and `GameVersion`. It is idempotent.
- **Rehook**: calls `HookActivityTracker::reset()`, clears `ShutdownCleanupDone`, `FreeLibraryHookActive` and `SkipDllUnloadOnExit`, resets the cancellation event, restores `Events*` from `SavedEvents*`, clears the render pipeline and `GameVersion`, increments the IPC generation, and starts a new `HydraHookMainThread`. It is a no-op while a worker is running. A stopped engine whose status block has `RehookSupported` can also be restarted by signaling its rehook event.
- **Callback tables**: `HydraHookEngineSet*EventCallbacks` writes both the live table and a saved copy. The worker zeroes the live tables on unhook; rehook restores the saved copies before `EvtHydraHookGameHooked` fires again.
- **Announcements**: the once-per-hook announcements are `ResettableOnce` members of `g_announce` in `Game.cpp`. The worker re-arms all of them and the engine pointer at the start of each run.
- **Serialization**: `LifecycleLock` (SRW lock in the engine struct) serializes unhook and rehook.

## Live State IPC

Every engine publishes a 64-byte pagefile-backed section and a companion auto-reset event in the session namespace. Both names include the process id and the host `HMODULE` as 16 uppercase hex digits:

- `Local\HydraHook.State.<pid>.<hostInstance>`
- `Local\HydraHook.Rehook.<pid>.<hostInstance>`

The status block (`HydraHookIpcStatus` in [EngineIpc.h](EngineIpc.h)) is version 1, magic `0x534B4848`. `State` is `Initializing`, `Running` (hooks installed), `Hooked` (a render API is active), `ShuttingDown`, or `Stopped`. `ShutdownOrigin` records `ExitProcess`, `PostQuitMessage`, `FreeLibrary`, `DllMainDetach`, or `ManualUnhook`. `Generation` starts at 1 and increments on every rehook. `Flags` reports `RehookSupported` and `DrainIncomplete`. `State` is stored last so a reader that samples it twice sees one transition.

- Creating the section or the event is best-effort: a failure is logged and hooking continues. Windows releases the section only after every handle is closed and every mapped view is unmapped, and the event only after every handle is closed. A reader that still holds one keeps that object after this engine closes its own.
- `HydraHookEngineUnhook` arms a thread-pool wait on the rehook event after the worker has stopped, which restarts that same engine via `HydraHookEngineRehook`. `PostQuitMessage` does the same when the explicit unload hook is available. The worker leaves the original load reference with the host across rehooks. An explicit eject cancels the wait and joins returning callbacks outside the loader lock before releasing that reference. A busy quit handler or active rehook can require a retry. `ExitProcess`, `FreeLibrary`, and `DllMain` detach do not arm it. The worker's `Running` publish does not write the graphics API, so a concurrent `Hooked` announcement keeps the API it stored. If the rehook callback cannot take the lifecycle lock, or the worker has not exited, it waits again after 100 ms without clearing the request. A worker that stops while that callback is still running registers its own wait without taking the callback's phase, and the callback leaves that registration armed.
- `HydraHookEngineDestroy` does not free the engine while that callback is queued or running, or while a rehook has started a worker that is still alive.

## Build Configuration

- **Output**: DLL (Debug/Release) or static library (Debug_LIB/Release_LIB). See [HydraHook.vcxproj](HydraHook.vcxproj).
- **Static library is the easier injection route**: linking it into the host DLL embeds the engine, so a single DLL is injected and no separate `HydraHook.dll` must be deployed or loaded. The DLL configurations suit consumers that want a shared engine binary.
- **Preprocessor defines** to exclude APIs:
  - `HYDRAHOOK_NO_D3D9`
  - `HYDRAHOOK_NO_D3D10`
  - `HYDRAHOOK_NO_D3D11`
  - `HYDRAHOOK_NO_D3D12`
  - `HYDRAHOOK_NO_COREAUDIO`
- **Dependencies**: vcpkg (spdlog, detours).
- **Public headers**: `include/HydraHook/Engine/` (HydraHookCore.h, HydraHookDirect3D9.h, HydraHookDirect3D10.h, HydraHookDirect3D11.h, HydraHookDirect3D12.h, HydraHookCoreAudio.h).

## Testing

From the repository root, run `bin\x64\HydraHook-LocksmithTests.exe --benchmark tests\Locksmith\fixtures` to replay the offline puzzles and compare navigation taps at equal solution lengths.

`HydraHookTests.exe` covers format parsing, stream generation and fallback, scoped HRESULT access, buffer pairing, ring overflow, PCM conversion, DSP and FFT behavior. The additional WASAPI smoke test opens an unstarted stream, checks a failed and successful buffer request and releases a silent frame. CI checks the recovery query and all four process audio exports. Deterministic fixtures exercise build rejection, callback scope, layout validation and generation changes. On a verified x64 build run `HydraHookTests.exe --verify-arc-recovery` to test a converted mono PCM16 stream and same-stride stereo PCM32 and Float32 streams opened before hooking. This command requires a working endpoint and fails if recovery is unavailable. The live test also requests cancellation twice from a second thread while the consumer polls. The process-loopback test checks activation and initialization on Windows build 20348 or later, starts playback before capture and exercises stop at several points during startup. Live checks skip without an endpoint or audio service. The Windows samples job builds and stages `HydraHook-Audio.dll` for x86 and x64.

The optional [offline AudioSes survey](../../scripts/audioses/) compares x64 Windows 10 and 11 DLLs and public symbols. Use `candidate.py --payload` to generate an exact-build AudioSes entry. The catalog workflow requires `HydraHookTests.exe --verify-audioses-catalog <candidate>` on matching Windows with a working playback endpoint before signing. CI checks packaging and rejects unsigned entries. To refresh x64 recovery, copy the matching signed asset from [audioses-catalog](https://github.com/nefarius/HydraHook/releases/tag/audioses-catalog) to `%LOCALAPPDATA%\HydraHook\HydraHookAudioSesCatalog.dll` and rehook. The engine never downloads or executes this file.

The tagged release workflow checks the staged and extracted archives against architecture-specific manifests. The x64 manifest requires the signed Locksmith DLL.

`tests/cpp/` builds three projects, wired into `HydraHook.slnx` under the `tests` folder. They build with the `Debug_LIB` and `Release_LIB` solution configurations and link the static library (the smoke host does; the smoke runner loads that host).

- `HydraHookTests` covers the C API init helpers, engine handle and custom-context checks (null config, null context, logging disabled at level `off`), async logging create/log/unhook/rehook/destroy, `SrwLock` RAII guards, `Hook` apply/remove/`remove_nothrow` including a rejected second apply, `HookActivityTracker`, utility functions (environment expansion does not keep a trailing NUL), exception types, crash-handler refcounting and snapshot promotion, the per-thread SEH translator, `FrameRate`, the ImGui sample's `ResettableInitGuard` (once-only init, reset, retry-on-failure, concurrent callers) and `WindowProcHook` (validation, forwarding, destroy cleanup, external subclass chaining, re-entrancy, cross-thread hook churn), `OverlayDrawStats` deferred worker logging, and `RgbReadback` LUT plus hoisted format coverage. `HookActivityTracker::reset`, `ResettableOnce`, `Hook` re-apply, and the `HydraHookEngineUnhook`/`HydraHookEngineRehook` handle checks are covered too. The IPC test creates an engine, reads `Local\HydraHook.State.*` through `Running` and a manual-unhook `Stopped`, signals `Local\HydraHook.Rehook.*`, and checks that generation 2 reaches `Running` before destroy removes both objects. No test exercises a real game hook/unhook/rehook cycle; the WARP smoke test covers a synthetic D3D11 one.
- `HydraHookTestHost` is a small DLL that enables D3D10/D3D11/D3D12 hooking and exports shared counters plus the engine `GameVersion`.
- `HydraHookWarpSmokeTests` loads `d3d12.dll` alongside `d3d11.dll`, creates a hidden window and a `D3D_DRIVER_TYPE_WARP` device, loads the host, and asserts the game-hooked callback, `GameVersion`, Present, Present1 (no second announcement), and ResizeBuffers callbacks. It then runs a full cycle on the same DLL and swap chain: `HydraHookEngineUnhook` (pre/post-unhook callbacks fire once, the DLL stays loaded, Present and ResizeBuffers still succeed without firing callbacks, a second unhook is a no-op), then `HydraHookEngineRehook` (the game-hooked callback fires again and Present and ResizeBuffers callbacks resume). A splash thread posts and consumes `WM_QUIT`. The test checks that an eject during the quit callback returns `ERROR_BUSY`, validates a stable stopped IPC snapshot, signals the named rehook event, observes new Present callbacks and ejects on a separate thread. It checks that the DLL disappears before loading the same path again, verifies fresh callbacks and ejects during a second recoverable stop.

The core CI job runs `HydraHookD3D12CaptureTests` against a synthetic WARP swap chain through the public readback API to check nonblocking submission, queue mismatch, completed-slot reclaim, concurrent submit/read, frame ownership after destroy, same-window swap-chain replacement, resize, and device removal. `HydraHookTests` also checks D3D12 resize deferral and uniform, mixed, and missing presentation queues. The tests also exercise a swap chain created before any engine hooks to check signature-gated late lookup. Run `HydraHookTests.exe --d3d12-resize-queues` to isolate the built-in two-queue test on a specific Windows build. CI also packages an unsigned catalog to check that its payload parses and that the production loader rejects it. The x64 job uploads the executable and sample candidate as the `hydrahook-dxgi-catalog-test` artifact for exact-build VM checks. The catalog release workflow runs `HydraHookTests.exe --verify-dxgi-catalog <candidate>` on the exact build before signing. The x64 diagnostic probe accepts an exact queue from the creation record, a uniform resize record, or the signature-matched DXGI getter. A mixed resize clears the recorded association and the getter resolves the queue per back buffer on supported builds. The public accessor retains its device-scoped fallback. Hosts can call `HydraHookEngineGetVerifiedD3D12CommandQueue` for exact lookup. The public `HydraHookEngineDeferD3D12Resize` function can defer a resize from its active pre-resize callback, causing DXGI to return `DXGI_ERROR_WAS_STILL_DRAWING` while GPU work drains. CI also runs `HydraHook-LocksmithTests`, which covers recognition and guidance across frame changes, and verifies synthetic and transcribed puzzles through `HydraHook-LocksmithLab`. Both executables build from the library solution configurations. The lab uses Windows Imaging Component for screenshot decoding.

## Extending HydraHook

### Adding a New D3D Version

1. Add a vtable prober class in `Game/Hook/` (e.g. inherit from `Direct3DBase` or follow the DXGI pattern).
2. Add hook installation in `Game.cpp` inside the appropriate `#pragma region`.
3. Add callback struct and `HydraHookEngineSetD3D*EventCallbacks` in `include/HydraHook/Engine/`.
4. Add `EventsD3D*` and `INVOKE_D3D*_CALLBACK` macro in [Engine.h](Engine.h).

### Adding a New Hook Target

1. Declare a `Hook<>` instance (static in `HydraHookMainThread`).
2. Obtain the target address (vtable index or exported function).
3. Call `hook.apply(target, lambda)` with a lambda that invokes pre/post callbacks and `call_orig`.
4. Register the callback in the engine config and callback struct.

### Custom Context

- Call `HydraHookEngineAllocCustomContext` before hooks run (e.g. in `EvtHydraHookGameHooked`).
- Access from callbacks via `HydraHookEngineGetCustomContext(Engine)` or `Extension->Context` in D3D11/12/ARC callbacks.
- D3D9 and D3D10 callbacks have no extension. Resolve the engine with `HydraHookEngineGetHandleFromD3D9Device` / `HydraHookEngineGetHandleFromD3D9ExDevice` (device argument) or `HydraHookEngineGetHandleFromD3D10SwapChain` (swap chain argument), then call `HydraHookEngineGetCustomContext`. The D3D10 lookup matches the swap chain of the most recent D3D10 `Present`/`Present1`.
- Free with `HydraHookEngineFreeCustomContext` before engine destroy.

## Exception Handling

| Exception | Cause |
|-----------|-------|
| `DetourException` | Detours API failures (attach/detach, transaction errors, target too small) |
| `ModuleNotFoundException` | Required DLL not loaded (e.g. d3d9.dll) |
| `ProcAddressNotFoundException` | GetProcAddress failed |
| `ARCException` | Core Audio COM failures (HRESULT) |
| `DXAPIException` | DirectX COM failures (HRESULT) |

All are caught in `Game.cpp` with `logger->error` or `logger->warn`; the engine continues and skips the failed API.

## File Reference

| File | Description |
|------|-------------|
| [Engine.cpp](Engine.cpp) | C API implementation: create, destroy, context, callbacks, logging |
| [Engine.h](Engine.h) | Internal engine struct, callback invocation macros, HookActivityTracker |
| [EngineIpc.h](EngineIpc.h), [EngineIpc.cpp](EngineIpc.cpp) | Shared-memory status block and rehook event |
| [Game/Game.cpp](Game/Game.cpp) | Main thread: hook installation, shutdown, D3D/Audio wiring |
| [Game/Game.h](Game/Game.h) | `HydraHookMainThread` declaration, `GetD3D12CommandQueueForSwapChain` |
| [Game/Shutdown.h](Game/Shutdown.h) | `ShutdownOrigin`, `PerformShutdownCleanup` |
| [Utils/Hook.h](Utils/Hook.h) | Detours `Hook<>` template |
| [Utils/SrwLock.h](Utils/SrwLock.h) | Header-only RAII guards for Win32 `SRWLOCK` |
| [Utils/Global.h](Utils/Global.h) | Environment expansion, process name |
| [Game/D3D12Readback.cpp](Game/D3D12Readback.cpp) | Public D3D12 readback ring, pixel pool, fence-event destroy |
| [CrashHandler.cpp](CrashHandler.cpp), [CrashHandler.h](CrashHandler.h) | Crash handler install/uninstall, per-thread SEH |
| [Exceptions.hpp](Exceptions.hpp) | Exception types |
| [Game/Hook/Direct3DBase.h](Game/Hook/Direct3DBase.h) | Abstract base for D3D vtable probers |
| [Game/Hook/Direct3D9.h](Game/Hook/Direct3D9.h) | D3D9 vtable indices |
| [Game/Hook/Direct3D9Ex.h](Game/Hook/Direct3D9Ex.h), [.cpp](Game/Hook/Direct3D9Ex.cpp) | D3D9Ex prober |
| [Game/Hook/Direct3D10.h](Game/Hook/Direct3D10.h), [.cpp](Game/Hook/Direct3D10.cpp) | D3D10 prober |
| [Game/Hook/Direct3D11.h](Game/Hook/Direct3D11.h), [.cpp](Game/Hook/Direct3D11.cpp) | D3D11 prober |
| [Game/Hook/Direct3D12.h](Game/Hook/Direct3D12.h), [.cpp](Game/Hook/Direct3D12.cpp) | D3D12 prober |
| [Game/Hook/DXGI.h](Game/Hook/DXGI.h) | IDXGISwapChain vtable indices |
| [Game/Hook/Window.h](Game/Hook/Window.h), [.cpp](Game/Hook/Window.cpp) | Temporary window for D3D device creation |
| [Game/Hook/AudioRenderClientHook.h](Game/Hook/AudioRenderClientHook.h), [.cpp](Game/Hook/AudioRenderClientHook.cpp) | Core Audio prober |
