# HydraHook-Audio

Visualize the game mix or one WASAPI output stream in a Direct3D application and optionally process its samples before playback.

## Quick start

1. On Windows 10 or 11, extract `HydraHook-Audio.dll` from the [release archive](https://github.com/nefarius/HydraHook/releases) matching your application's architecture. D3D9/9Ex, 10 and 11 support x86 and x64; D3D12 requires x64.
2. In your own test application, load the DLL with `LoadLibraryW` before opening the audio stream. Allow the hook worker to finish initialization. For existing playback, the sample automatically tries to recover direct streams without changing the playback device. On Windows build 20348 or later, Auto uses process loopback when no audible verified stream is available for 500 ms. Choose **Game mix** to follow the process and its children continuously. This 48 kHz stereo PCM16 source is read-only.
3. Play audio. **Exact** identifies a verified stream. **Mix fallback (no PCM)** shows the default endpoint format for reference only. No buffer is read or modified in that state.

F12 hides or shows the HUD. Shift+F12 opens or closes the interactive controls. While controls are open, the overlay consumes keyboard and mouse window messages across the game window, including raw keyboard and mouse input. Button and key releases follow the original press across panel changes, with separate tracking per raw device. Releases with no observed press go to the game. Input capture starts after the renderer accepts a panel draw for the original window. D3D12 also checks the queue and back buffer. Windows delivers a raw mouse report as a unit. A game-owned release takes priority, so the game also receives any motion, presses or panel-owned releases in that report. A panel-owned release otherwise suppresses the whole report. New presses follow the recipient of the report. After 500 ms without a frame, Shift+F12 can return control through the window thread. Unhook signals cancellation even during a stalled mix read. The last reader or owner releases the handle. Rehooking a retained scene starts a fresh game mix. The passive HUD does not take input.

- Choose a 512, 1024 or 2048 frame Hann window, bars or curve, and an optional left-channel waveform. The 48 bands span 20 Hz–20 kHz; only frequencies resolved by the FFT below Nyquist contribute.
- The meters show post-processing stereo RMS and peak in dBFS. Mono feeds both sides; multichannel visualization averages alternating channels, sharing an odd last channel. This is not a speaker-aware surround mix.
- **In-place DSP** starts bypassed. Reduce playback volume before enabling gain (−36 to +12 dB), mute, soft limiting or Night Mode compression with makeup gain. These settings affect all channels of the selected stream. Hiding the HUD does not disable processing. Clearing **Enable** bypasses DSP and resets the Night Mode compressor.

## Limits

The HUD identifies the metered stream and shows pending manual switches. Auto follows audible verified streams with a 500 ms hold during quiet passages. Open the Stream list to compare pre-DSP RMS, peak and silent packet counts for up to 16 streams. If all meters are busy when a manually selected stream returns, it replaces the least recently updated meter. Select a stream manually to enable DSP. Changing the selection disables processing and resets Night Mode compression, even when returning to the same stream. If another stream is being metered, pinned DSP continues and skips visualization for that packet. The individual stream list includes both tracked and recovered direct streams. The HUD marks a late stream with `(recovered)`. The sample uses the public `HydraHookEngineGetARCFormatWithRecovery` query by default. Recovery covers x64 AudioSes.dll 10.0.26100.9756 and 10.0.26100.10248 with supported shared mono and stereo layouts at 44.1 or 48 kHz. Unknown builds keep existing playback on the read-only mix until a verified stream becomes available. Manual selection and explicit DSP enablement are still required. Game mix capture runs independently of that list. Supported formats are interleaved float32 and PCM8/16/24/32, up to 32 channels. Unsupported or unverified streams pass through unchanged. Silent packets contribute zeros without reading the buffer.

The sample skips packets without matching stream and packet IDs, including when callback registration interrupts delivery. The audio callback sends stereo frames through a bounded queue. A slow renderer drops visualization frames without delaying playback. The render thread computes the FFT. No samples are recorded to disk.

## Build and test

Use Visual Studio 2026 18.12 or newer, MSVC v145 14.52 or newer, C++23 and Windows SDK 10.0.26100.0. From a Developer Command Prompt at the repository root:

```bat
git submodule update --init --recursive
prepare-deps.bat x64
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 "/t:samples\HydraHook-Audio;tests\HydraHookTests"
bin\x64\HydraHookTests.exe
```

The sample is `bin\x64\HydraHook-Audio.dll`. For x86 use `Win32` in both build commands and `bin\x86` for outputs. The live smoke test needs a default render endpoint; DSP tests do not.

## Support and license

Use only in applications you own. No support for protected processes, ARM or UWP. See [support policy](../../README.md#support) and [MIT license](../../LICENSE). Uses [Dear ImGui](https://github.com/ocornut/imgui), the [shared overlay host](../HydraHook-ImGui/) and [Microsoft WASAPI](https://learn.microsoft.com/windows/win32/coreaudio/wasapi). Windows and DirectX are Microsoft trademarks.
