# lk-plugin-builder

LoopKit Creator turns a `project-v1` JSON spec into a native audio plug-in. This repository holds
the shared C++17 DSP core, the minimal VST3 wrapper and a GitHub Actions pipeline that builds
downloadable plug-ins on GitHub-hosted runners — no JUCE, no VSTGUI.

| Target | Runner | Output |
| --- | --- | --- |
| `win` | `windows-latest` | `<Name>.vst3/` (x86_64 VST3 bundle, MSVC, Visual Studio 17 2022 generator) |
| `mac` | `macos-latest` | `<Name>.vst3/` (VST3, universal arm64 + x86_64) + `<Name>.component/` (AUv2 via the VST3 SDK `auwrapper`, embeds the VST3 bundle) |

## Repository layout

```
dsp/                      framework-agnostic DSP core (creator_chain, creator_delay)
wrapper/wrapper.cpp       custom SingleComponentEffect VST3 wrapper (reads generated config header)
tools/export-plugin.mjs   spec JSON -> generated C++ config + CMake -> native build
tools/creatorSpec.mjs     authoritative project-v1 validator (copy of lk-live server/functions-server/creatorSpec.mjs)
tools/zip-dir.mjs         dependency-free zip writer used to package the artifact
fixtures/echo-effect.project.json   example spec ("Echo Lab")
.github/workflows/build.yml         workflow_dispatch pipeline
```

## Using the workflow

Trigger `build.yml` with `workflow_dispatch`:

```bash
# macOS/Linux
SPEC=$(base64 -w0 fixtures/echo-effect.project.json)   # macOS: base64 -i fixtures/echo-effect.project.json
gh workflow run build.yml -R plugmakr/lk-plugin-builder \
  -f spec_b64="$SPEC" -f build_id=smoke1 -f target=win

gh run list -R plugmakr/lk-plugin-builder --workflow build.yml --limit 3
gh run watch <run-id> -R plugmakr/lk-plugin-builder
gh run download <run-id> -R plugmakr/lk-plugin-builder -n lk-plugin-smoke1-win -D out/
```

`run-name` is `lkc-<build_id>-<target>`, so runs are easy to identify.

| Input | Type | Meaning |
| --- | --- | --- |
| `spec_b64` | string | Base64 of the project-v1 JSON document (whitespace ignored) |
| `build_id` | string | Short id (`A-Za-z0-9._-`, max 48 chars); used in the run name and artifact name |
| `target` | string | `win` or `mac` |

### Artifacts

* `lk-plugin-<build_id>-<target>` — one zip: `lk-plugin-<build_id>-<target>.zip`, retained 7 days.
  * **win**: `<Name>.vst3/Contents/x86_64-win/<Name>.vst3`, `moduleinfo.json`, `<slug>.export.json`
  * **mac**: `<Name>.vst3/Contents/MacOS/<Name>`, `<Name>.component/Contents/MacOS/<Name>` (AUv2),
    `<Name>.component/Contents/Resources/plugin.vst3/` (self-contained copy of the VST3 bundle),
    `<Name>.component/Contents/Info.plist` (`AudioComponents` entry: type `aufx`, manufacturer `Lkcp`,
    subtype = first 4 hex chars of the spec UUID), `<slug>.export.json`
* `lk-plugin-<build_id>-<target>-logs` — `build.log`, export JSON (always uploaded, `if: always()`, 3 days).

`<slug>.export.json` records plugin identity/FUID, nodes, parameter table, bundle paths, binary
size + SHA-256, `moduleinfo.json` path, SDK dir/tag/commit, generator and timings.

## SDK and build approach

* **Steinberg VST3 SDK** `v3.8.1_build_84` (commit `3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96`),
  cloned shallow (`--depth 1 --branch <tag>`) with only `base`, `pluginterfaces`, `public.sdk`,
  `cmake` submodules — **no vstgui**. The SDK tree is cached with `actions/cache`
  (`vst3sdk-<runner.os>-v3.8.1_build_84-v1`, path `.sdk`); on a cache miss `tools/export-plugin.mjs`
  clones it into `.sdk/vst3sdk`.
* **Windows**: CMake `Visual Studio 17 2022` generator (auto-detected from the installed MSVC via
  `vswhere`, override with `--generator`), `-A x64`, MSVC Release; `smtg_add_vst3plugin`
  with `SMTG_CREATE_BUNDLE_FOR_WINDOWS=ON` produces `<Name>.vst3/Contents/x86_64-win/<Name>.vst3`;
  the SDK validator and moduleinfotool run as post-build steps.
* **macOS**: CMake `Xcode` generator (required by the SDK's AUv2 module).
  * VST3: same `smtg_add_vst3plugin` target, built universal (`CMAKE_OSX_ARCHITECTURES=arm64;x86_64`,
    and the SDK's own `SMTG_BUILD_UNIVERSAL_BINARY`). `--arch native` disables universal.
  * AUv2: the SDK's `cmake/modules/SMTG_AddVST3AuV2.cmake` (`smtg_target_add_auv2`), which builds
    `public.sdk/source/vst/auwrapper/*.mm` into a `.component` that hosts `Contents/Resources/plugin.vst3`.
    The SDK auto-detects Apple's AudioUnitSDK at `<vst3sdk>/external.apple.audiounitsdk`, so the
    exporter clones `https://github.com/apple/AudioUnitSDK` there when missing.
  * The exported `.component` gets a real copy of the VST3 bundle at `Contents/Resources/plugin.vst3`
    (the SDK only creates a symlink to the build tree), so the artifact is relocatable.
  * `MACOSX_DEPLOYMENT_TARGET=11.0` (arm64 slices), ad-hoc code signing (no certificate needed).

## macOS signing / notarization (optional)

Set any of these repository secrets; the workflow never fails when they are absent:

| Secret | Purpose |
| --- | --- |
| `APPLE_CERT_P12_BASE64` | Base64 of a Developer ID Application `.p12` |
| `APPLE_CERT_PASSWORD` | Password for the `.p12` |
| `APPLE_TEAM_ID` | Apple Developer team id (used by notarization) |
| `NOTARY_APPLE_ID` | Apple ID for `xcrun notarytool` |
| `NOTARY_APPLE_APP_PASSWORD` | App-specific password for notarytool |

* Only `APPLE_CERT_P12_BASE64` + `APPLE_CERT_PASSWORD`: imports the cert into a temporary keychain and
  codesigns the embedded VST3, the `.vst3` bundle and the `.component` (hardened runtime, timestamp).
* With `NOTARY_APPLE_ID`, `NOTARY_APPLE_APP_PASSWORD` and `APPLE_TEAM_ID` also set: each bundle is
  zipped with `ditto`, submitted with `notarytool submit --wait`, stapled and validated.
* No secrets: artifacts stay **ad-hoc signed / unsigned** (local DAWs such as Ableton, Reaper, Logic,
  Studio One, FL Studio load unsigned local plug-ins; Gatekeeper only matters for distribution).

## Local usage

```bash
node tools/export-plugin.mjs fixtures/echo-effect.project.json ./out --target win            # Windows host
node tools/export-plugin.mjs fixtures/echo-effect.project.json ./out --target mac --no-build  # dry run anywhere
node tools/export-plugin.mjs fixtures/echo-effect.project.json ./out --target mac --arch native
node tools/export-plugin.mjs fixtures/echo-effect.project.json ./out \
  --target win --build-dir ./build --sdk C:/path/to/vst3sdk
node tools/zip-dir.mjs ./out lk-plugin-demo-win.zip
```

Options: `--target win|mac`, `--no-build`, `--build-dir <dir>`, `--sdk <vst3sdkDir>`,
`--arch universal|native`, `--generator <cmake generator>`. Environment: `LK_VST3SDK_DIR`,
`LK_VST3SDK_TAG`, `LK_CMAKE`, `LK_GENERATOR`, `LK_MAC_ARCH`, `LK_MAC_CODESIGN_IDENTITY`.

Requires Node 18+, CMake 3.25+ (4.x works, `CMAKE_POLICY_VERSION_MINIMUM=3.5` is passed), and on
Windows the MSVC x64 toolchain; on macOS Xcode command line tools.

## License

Proprietary — © LoopKit. All rights reserved. Public visibility is intentional (CI builds on
GitHub-hosted runners). See `LICENSE`.
