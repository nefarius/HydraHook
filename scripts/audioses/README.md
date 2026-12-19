# Offline AudioSes layout survey

This developer tool groups x64 Windows 10 and 11 AudioSes images by the four fields used by [ArcRecovery](../../src/HydraHook/Game/ArcRecovery.cpp). It reads PE files and public PDBs as data. It never loads a DLL, opens an audio endpoint, updates a runtime catalog or enables a build in HydraHook.

## Reproduce the survey

Use Python 3.11 or later with a virtual environment. From the repository root on Linux, run the following commands. Use a private cache outside the checkout. Allow roughly 1 GB for the initial download.

```sh
python3 -m venv /tmp/audioses-env
. /tmp/audioses-env/bin/activate
python -m pip install -r scripts/audioses/requirements.txt
python -m unittest discover -s scripts/audioses -v

# Optional online step, reusable across offline runs
python scripts/audioses/fetch.py /tmp/audioses-cache

# No network access required below
python scripts/audioses/survey.py /tmp/audioses-cache --json exact.json
python scripts/audioses/survey.py /tmp/audioses-cache --include-alternates --json expanded.json
```

### Cache layout

- The collector saves the [Winbindex snapshot](https://winbindex.m417z.com/data/by_filename_compressed/audioses.dll.json.gz) as `<cache>/audioses.json.gz`.
- Both tools limit the index to 16 MiB compressed and 16 MiB expanded. They reject larger snapshots before parsing JSON.
- Use a filesystem that supports hard links for the initial download. The first collector to publish a valid snapshot pins it for the cache. If another collector's download or validation fails, it uses the pinned snapshot if one is already available. Otherwise, rerun the collector to retry.
- For each distinct timestamp and image size, it requests one DLL from the [Microsoft symbol server](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/microsoft-public-symbols), then the public PDB identified by that DLL.
- Each pair goes in `<cache>/<lowercase DLL SHA-256>/` as `AudioSes.dll` and `audioses.pdb`. You can supply your own pairs in the same layout.
- Rerun the collector to resume. It downloads the live index only when `audioses.json.gz` is missing. Use a fresh cache for a new index.
- To reproduce the [2026-12-18 results](#results-on-2026-12-18), retain that run's `audioses.json.gz` and cached DLL/PDB pairs. Check that `index_sha256` in the JSON report matches the SHA-256 recorded below.

### Alternate revisions

- Several signed revisions can share a lookup key. The collector stores each DLL under its actual hash.
- The default report counts only exact index matches.
- `--include-alternates` adds unindexed images that share an indexed key. Each uses its own file version and leaves missing index rows unresolved.

### Output and exit status

- The JSON records the SHA-256 of the compressed snapshot used for the survey, per-image sources, CodeView identities, PDB hashes, evidence and reasons for unresolved rows.
- Missing or non-text index versions appear as an empty `index_version`. The image version comes from the DLL's own version resource.
- The survey exits nonzero if it finds no groups. Check unresolved rows even when the command succeeds.

## How to read the results

### Checks performed

- Validate the PE architecture and CodeView record, then match the PDB GUID and age.
- Locate the public render methods and check their consecutive slots in read-only data. Cross-check the render vtable symbol when present.
- Bound decoding with x64 runtime function entries, including contiguous [chained unwind regions](https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64).
- Trace register copies and loads from the render interface. Discard conflicting paths at control-flow joins.

### Field heuristics

- **Format pointer** — Both buffer methods multiply the frame count by a word at the position of `WAVEFORMATEX::nBlockAlign`.
- **Parent and share mode** — Both methods compare the same 32-bit field on a common parent. At least one compares it to the literal value one, consistent with exclusive mode.
- **Activity ID** — A 16-byte load from that parent immediately before the activity-control call suggests the client activity ID.

These clues depend on the compiler. Static analysis cannot establish storage lifetime, sharing semantics or identity stability.

### Result labels

- **Candidate** means both methods agree on all four field positions.
- **Partial** means the activity field could not be established in either method. This leaves stream identity unverified.
- **Unresolved** covers missing inputs, unsupported formats, conflicts and ambiguous matches.
- **All names** counts PDBs with the render and both parent vtable names used for the current implementation. A missing name says nothing definitive about the object layout.

Only use the survey to prioritize live testing. Verify a candidate on matching Windows with `HydraHookTests.exe --verify-audioses-catalog <candidate>` before considering runtime support. The existing read-only fallback stays in effect on unverified builds.

## Generate a candidate for live testing

Run `candidate.py` on one hash directory. This example uses the verified reference image.

```sh
python scripts/audioses/candidate.py /tmp/audioses-cache/7c686a94d68d046cd1f66d6f913cb18313b28a0348b22b0131d01bc90a560a52
```

The command prints an unverified C++ initializer to stdout. It checks the DLL hash, PDB identity, mapped CodeView prefix, both methods, four member offsets and three unique named vtables. It leaves the source tree unchanged. The reference initializer should match [ArcBuild.h](../../src/HydraHook/Game/ArcBuild.h) apart from the comment.

## Publish an AudioSes entry

Run `python scripts/audioses/candidate.py --payload <hash-directory>` to print the same descriptor as a 144-character HHA1 hex record. Review the evidence and confirm the installed AudioSes.dll hash on the trusted x64 Windows verifier. Never replace the system DLL for testing.

Dispatch **Publish verified DXGI or AudioSes catalog entry** from master, choose `audioses` and paste the hex into `audioses_payload`. The workflow requires a runner labeled `hydrahook-audioses-catalog` with that exact build and a working default playback endpoint. The runner receives no signing credentials.

To rehearse locally, use PowerShell 7.4+ in the VS 2026 x64 developer environment with the C++ toolset and Windows SDK installed. Run from the repository root with Python 3.11+ and replace the example directory with the matching DLL/PDB pair from the survey cache.

```powershell
git submodule update --init --recursive
./prepare-deps.bat x64
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64 /p:VcpkgManifestInstall=false '/t:tests\HydraHookTests'

python -m pip install -r scripts/audioses/requirements.txt
$hashDirectory = 'C:\audioses-cache\<hash-directory>'
$payload = python scripts/audioses/candidate.py --payload $hashDirectory
$entry = & ./.github/scripts/New-CompatibilityCatalog.ps1 -AudioSesPayload $payload -OutputDirectory candidate
& ./bin/x64/HydraHookTests.exe --verify-audioses-catalog $entry.FullName
```

The test opens three silent streams before hooking and forces only the candidate for recovery. A skipped endpoint, mismatched identity or failed packet check blocks signing. A separate job rechecks the candidate hash, signs it and verifies the engine pin and unchanged descriptor. The `audioses-catalog` prerelease retains `HydraHookAudioSes-<guidN>-<age>-<publisher-key-sha256>.dll` for each identity and signing key. Install one matching asset as `%LOCALAPPDATA%\HydraHook\HydraHookAudioSesCatalog.dll` before the next hook. Built-in entries remain usable without it.

## Results on 2026-12-18

The index snapshot had SHA-256 `42f6bcfb35cad056cbe3c609521209f66e2923dbf846157c099c4bf05f483b61`. Of 240 x64 hashes, 173 yielded exact DLL/PDB pairs. The server returned other revisions for 64 hashes, two index rows lacked image size and one PDB was unavailable. Including 47 distinct alternate images brought the total to 220 pairs. Both surveys yielded **nine four-field candidates and three partial groups**.

Each row describes a different field pattern. Counts refer to distinct DLL hashes. Build numbers come from file versions, and the ranges below describe observed revisions only.

| AudioSes build and revision | Evidence | Exact | Additional | All names |
| --- | --- | ---: | ---: | ---: |
| 10240 | Partial | 11 | 0 | 0 |
| 10586 | Partial | 3 | 0 | 0 |
| 14393 | Partial | 45 | 0 | 0 |
| 15063, 16299 | Candidate | 20 | 3 | 0 |
| 17133, 17134 | Candidate | 9 | 3 | 0 |
| 17763 | Candidate | 16 | 8 | 0 |
| 18362 | Candidate | 11 | 5 | 0 |
| 19041.264–746 | Candidate | 2 | 2 | 0 |
| 19041.789–7940 | Candidate | 9 | 7 | 0 |
| 22000 | Candidate | 2 | 2 | 0 |
| 22621.741–4169, 26100, 28000 | Matches the four fields of 26100.10248 | 44 | 14 | 43 |
| 22621.4746–5771 | Candidate | 1 | 3 | 0 |

All 32 sampled 26100 DLLs and 11 analyzed 28000 DLLs have the reference field pattern and all three vtable names. The other 15 images sharing that pattern are from 22621. The differences within 19041 and 22621 are why a build-number range is insufficient as a runtime gate.
