# AGENTS.md

Guidance for AI coding agents working in this repository.

## Branch and pull request workflow

Do not implement or commit work on `master`. Before editing, confirm the current branch is the requested work. If it is not, create a branch from up-to-date `master` (`feat/…`, `fix/…`, or `chore/…`) and do the work there. Open a pull request. Do not push commits directly to `master`.

When a reviewer (human or bot) leaves inline findings, verify each claim against the current code before changing it. Fix findings that are still valid. Leave pre-existing or out-of-scope items alone and say why.

Do not merge on a green `build` check alone. A passing build does not mean review threads were addressed. Before merging, query review threads for the pull request's current `headRefOid`:

```powershell
gh api graphql -f query='
  query($owner:String!,$repo:String!,$pr:Int!,$reviewCursor:String,$threadCursor:String) {
    repository(owner:$owner, name:$repo) {
      pullRequest(number:$pr) {
        headRefOid
        reviews(first:100, after:$reviewCursor) {
          pageInfo { hasNextPage endCursor }
          nodes { author { login } state commit { oid } }
        }
        reviewThreads(first:100, after:$threadCursor) {
          pageInfo { hasNextPage endCursor }
          nodes {
            isResolved
            comments(first:1) { nodes { author { login } body path line } }
          }
        }
      }
    }
  }' -f owner=nefarius -f repo=HydraHook -F pr=<num>
```

Page `reviews` with `$reviewCursor` and `reviewThreads` with `$threadCursor` while each connection's `hasNextPage` is true. Merge only when, for that `headRefOid`, every `reviewThreads` node has `isResolved: true`, and every human `CHANGES_REQUESTED` review is followed by an approval from that same reviewer or by dismissal of that review. An approval from a different reviewer does not clear it.

## Documentation

Keep these in sync with user-facing or architectural changes:

| Change | Update |
|---|---|
| Public C API, engine behavior, hook flow | `README.md`, `src/HydraHook/README.md`, Doxygen comments on `include/HydraHook/**` |
| Sample behavior | `samples/README.md` and that sample's `README.md` |
| Dependencies or supported platforms | `README.md`, `vcpkg.json` |
| CI, tests, or release layout | `README.md`, `src/HydraHook/README.md` Testing section |

There is no HydraHook section on docs.nefarius.at. Do not invent one.

## Build, tests, and dependencies

- Default branch is `master`. Solution is `HydraHook.slnx`. Toolset is v145 (Visual Studio 2026) and the language standard is C++23. Configurations: `Debug`, `Debug_LIB`, `Release`, `Release_LIB` for `Win32` and `x64`.
- `Debug` / `Release` produce `HydraHook.dll`. `Debug_LIB` / `Release_LIB` produce the static library and build the samples and `tests/cpp` projects against it.
- vcpkg is a submodule. The manifest baseline is pinned in `vcpkg-configuration.json`. Triplets are `x86-windows-static` and `x64-windows-static` from the `triplets/` overlay: OpenCV is limited to the modules the sample links, with baseline SIMD only. CI passes `.github/vcpkg-triplets/`, which adds `VCPKG_BUILD_TYPE release`. `Directory.Build.targets` consumes `vcpkg_installed/<triplet>/<triplet>/`, the directory this vcpkg tool fills when the MSBuild install root is `vcpkg_installed/<triplet>/`.
- `.github/workflows/build.yml` builds core/tests, the ImGui/FPS/DirectXTK samples, and the OpenCV sample in separate jobs. The OpenCV job installs its vcpkg dependencies and saves that cache.
- Install dependencies with `prepare-deps.bat` (both triplets), `prepare-deps.bat x64`, or `prepare-deps.bat Win32`.
- Build:

```text
msbuild HydraHook.slnx /m /p:Configuration=Release_LIB /p:Platform=x64
msbuild HydraHook.slnx /m /p:Configuration=Release /p:Platform=x64 "/t:core\HydraHook"
```

Use `Platform=Win32` for x86. `Release_LIB` writes test executables to `bin\x64` or `bin\x86`.

The core project writes per-configuration output: `Release` produces `bin\<arch>\HydraHook.dll` plus its import library; `Release_LIB` produces the static `bin\Release_LIB\<arch>\HydraHook.lib`; Debug configurations use `bin\<Configuration>\<arch>\`. The outputs do not collide, so no cleanup is needed when switching configurations.

- Run `bin\<arch>\HydraHookTests.exe` and `bin\<arch>\HydraHookWarpSmokeTests.exe`. The smoke test needs `HydraHookTestHost.dll` beside it and a D3D11 WARP device.

## Releases

Tag `vX.Y.Z` or `vX.Y.Z-preNNN`. `.github/workflows/build.yml` builds, tests, signs, and publishes `HydraHook-x86.zip` and `HydraHook-x64.zip`.

Before the first tagged release, the `nefarius/HydraHook` repository needs:

- Secret `SIGN_RELAY_CI_TOKEN`
- Variable `SIGN_RELAY_SERVER` if it should not use `https://signrelay.api.nefarius.systems/`

## Source constraints

- Keep the public C API stable. Error codes live in `include/HydraHook/Engine/HydraHookCore.h`.
- Treat samples as external consumers of HydraHook, including samples that link the static library. Use only public core headers under `include/HydraHook/` and public API symbols. Do not include private headers, add `src/HydraHook` to a sample's include paths, or call core internals. If a sample needs a capability the public API does not expose, add a supported public API first.
- Shutdown and loader-lock paths use `Hook::remove_nothrow` and `HookActivityTracker::Guard`. Do not replace those with throwing `remove()` on the detach path.
- New and edited source and config files are UTF-8 without BOM.
- Behavior changes in the engine, the public headers, or `tests/cpp` need a matching update under `tests/cpp`.
