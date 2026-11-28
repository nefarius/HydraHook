# Locksmith fixture collection

Keep recordings and game screenshots in a local directory outside the repository. The repository fixture directory is for small synthetic cases and any explicitly selected game fixture with a clear regression purpose. Preserve uncropped PNGs for detection and take any derived crops from those originals.

## First recording

1. Use 1920×1080 SDR with default UI scaling. Record the game build, lock location, difficulty rating, training level, resolution, UI scale, graphics and brightness settings, language, and input device.
2. Record a few seconds of ordinary gameplay, the difficulty prompt, and the untouched interface. Let the UI settle before the first action.
3. Select each plate without moving it and pause. Make exactly one successful left or right step per plate, when possible, with a pause after each step. Record the selected row and direction as you go. Test both directions on the same row where it is safe to do so.
4. Capture a blocked move, reset, and cancel/reopen where practical. Record the last successful move and completion if available. Leave the recording running across transitions so it shows the difference between held inputs and individual steps.

Extract and label a stable before/after PNG pair for each action. Keep transition and negative frames in separate directories. For each pair record the timecodes, displayed row order, positions before and after, selected row, action, and whether the interface fully settled. Use top-to-bottom row numbers and explicitly record uncertain labels as unknown. Report links as observed per-action effects and record the evidence pair for each effect. A move with no observed position change is insufficient evidence for an independent plate.

## Expanding the corpus

Add initial, partial, completed, transition, and negative frames across available ratings and training levels. Include different selected rows and link layouts, 1440p and 4K, alternative aspect ratios, UI scales, brightness and graphics settings, German and English, and both keyboard and controller prompts. Keep every recording of a given lock together when separating calibration from regression fixtures. Finalize the image ground-truth schema after the first annotated session establishes which fields are visible and which need multiple frames.
