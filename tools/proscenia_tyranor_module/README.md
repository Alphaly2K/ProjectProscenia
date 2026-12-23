# Proscenia Tyranor-Next Compatibility Layer

This directory contains the thin Android APK entry shell for
[Tyranor-Next third-party runtime modules](https://github.com/SIRENA-Core/Tyranor-Next/blob/main/docs/%E7%AC%AC%E4%B8%89%E6%96%B9APK%E8%BF%90%E8%A1%8C%E6%97%B6%E6%A8%A1%E5%9D%97%E6%8E%A5%E5%85%A5%E6%8C%87%E5%8D%97.md)
(protocol v1).

It is **not** a standalone project or copied fork. Its Gradle script points
`externalNativeBuild.cmake.path` directly at the repository root
`CMakeLists.txt` and builds the mainline `proscenia_tyranor_jni` target (backed
by `proscenia_tyranor_compat`, which links only `proscenia_engine`).

## Implemented Scope

- Module identity: `com.tyranor.runtime.proscenia` (`minSdk = 26` for native `AAudio`)
- Discovery & launch: `com.tyranor.runtime.action.LAUNCH` + `CATEGORY_DEFAULT`,
  `com.tyranor.runtime.MANIFEST` pointing to `@raw/tyranor_runtime`
- Static scan markers: `match: "all"` on `["UnityPlayer.dll", "MonoBleedingEdge", "*_Data"]`
- Settings (v1): top-level `width`, `height`, `skip_splash`, `silent`, `debug_trace`
  plus `runtime_paths` card containing optional `bcl_dir` folder (`forbid_jit` is
  always forced `true` and cannot be overridden)
- Launch inspection: `prepare_launch()` validates `FOLDER_PATH`, parses optional
  `SETTINGS` safely, calls `probe_player_directory()`, and builds a `RuntimeConfig`
- Playtime reporting (v1): `TyranorPlaytimeTracker` atomically writes
  `<FOLDER_PATH>/<packageName>.tynplaytime` via `.tmp` + `fsync` + `rename`
- Android platform backends (decoupled via abstract interfaces):
  - `EglGlesRenderBackend` (`proscenia_render_gles`, EGL + OpenGL ES 3.0, offscreen pbuffer,
    `ANativeWindow` surface attachment, render targets, blend/mask shader parity, scissor,
    RGBA8 readback)
  - `AAudioBackend` (`proscenia_audio_aaudio`, API 26+ shared float32 mixer with resampling,
    looping S16 voices, lock-free float32 stream rings, disconnect recovery)
  - `LaunchActivity` mounts a `SurfaceView` wired to `EglGlesRenderBackend` on a dedicated
    native game/render thread, initializes `AAudioBackend` (unless `silent=true`), forwards
    touch events to `UnityObjectBridge`, and (when built with
    `-PprosceniaLeanClrDir=... -PprosceniaLeanClrBuildDir=...`) boots **LeanCLR (no-JIT)**
    via `RuntimeInitializeOnLoads.json` + `level0` (`Background` crossfades, UGUI
    `Image`/`RawImage`/9-slice, `AudioClip.Create` PCM streaming, coroutines, `Task.Run`).
  - Optional `-PprosceniaBcdecDir=...` / `-PprosceniaCrunchDir=...` / `-PprosceniaStbDir=...`
    Gradle properties forward directly to the mainline CMake build.

## Not Yet Implemented

- `saves` and `fileImports` are intentionally omitted from `tyranor_runtime.json`
  until persistent `PlayerPrefs`/save storage is wired to a fixed game subdirectory.
- Android text rasterization (TMP SDF / TTF / system font fallback), FSB5 Vorbis setup
  headers, and Live2D `PurismCore` P/Invokes are not yet wired into `LaunchActivity`.

## Including in an Android Gradle Build

Include this module directory from your parent Android Gradle root `settings.gradle.kts`:

```kotlin
include(":proscenia-tyranor-module")
project(":proscenia-tyranor-module").projectDir = file("tools/proscenia_tyranor_module")
```
