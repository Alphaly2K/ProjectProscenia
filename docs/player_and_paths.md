# Unified SDL3 Player & Unity Application Paths

This document reflects the current unified player architecture and `UnityEngine.Application` directory/identity contracts. Earlier entries in [progress_report.md](progress_report.md) are kept as historical milestone logs (predating the SDL3 consolidation).

## Unified Player (`tools/proscenia_player/`)

Proscenia maintains a single desktop player executable target: **`proscenia_player`**, built on **SDL3** (`SdlGpuRenderBackend` and `SdlAudioBackend`). Legacy Apple-only `MetalRenderBackend`, `AVAudioEngineBackend`, `main.mm`, and separate Apple smoke tools have been removed in favor of unified cross-platform SDL3 paths.

`RenderBackend` and `AudioBackend` remain abstract interfaces so `SdlGpuRenderBackend`, `EglGlesRenderBackend`, `NullRenderBackend`, `SdlAudioBackend`, `AAudioBackend`, and `NullAudioBackend` remain decoupled and independently testable.

### Usage

```bash
./build-mac/proscenia_player <unity-game-dir> [<bcl_dir>] [options]
```

Common options:

- `--frames=N` — exit after `N` frames (`0` runs until the window closes).
- `--width=W` / `--height=H` — initial logical canvas/window size (default `1280x720`; aspect ratio is locked across windowed and fullscreen modes with centered letterboxing/pillarboxing when the display aspect differs).
- `--fullscreen` — start in fullscreen mode (`Alt+Enter` or `F11` toggles fullscreen interactively).
- `--renderer=sdl_gpu` — renderer backend selection (default `sdl_gpu`).
- `--backend=auto|leanclr|mono|il2cpp|il2cpp-wire` — scripting backend selection.
- `--jit` / `--no-jit` — override target-default JIT policy (`proscenia::target_allows_jit()`; desktop/Android default to JIT allowed, iOS strictly enforces No-JIT).
- `--mono-lib=<dylib>` — explicit path to `libmonobdwgc-2.0.{dylib,so}` (open-source `Unity-Technologies/mono`) or `libmonosgen-2.0.{dylib,so}` for `--backend=mono`.
- `--leanclr-aot-lib=<dylib>` — optional dynamic LeanAOT native module for `--backend=leanclr`.
- `--silent` — mute audio output while keeping audio streams active.
- `--skip-splash` / `--min-loading-ms=N` — skip or configure the boot splash duration.
- `--ignore-quit` — ignore `Application.Quit()` requests during automated runs.
- `--persistent-dir=<dir>` — override `Application.persistentDataPath`.
- `--cache-dir=<dir>` — override `Application.temporaryCachePath`.
- `--log-path=<file>` — override `Application.consoleLogPath`.
- `--vorbis-headers=<dir>` — optional FSB5 Vorbis setup header directory.
- `--wire-lib=<dylib>` / `--wire-dllhost=<dylib>` / `--wire-dll-dir=<dir>` / `--wire-map=<key>:<dll>:<export>:<sig>` — ProsceniaWIRE DLL host integration.
- `--perf-phases` / `--mem-stats` — emit per-phase CPU/script/render timing and memory diagnostics.
- `--diag-ui` / `--diag-go=FRAME:NAME` / `--invoke-beh=Type:Method` / `--dump-frame=N:<path.png>` — diagnostic and automation helpers.
- `--click-norm=FRAME:NX,NY` / `--move-norm=FRAME:NX,NY` / `--tap-norm=FRAME:NX,NY` / `--hold-norm=FRAME:HOLD_FRAMES:NX,NY` / `--drag-norm=FRAME:HOLD_FRAMES:NX1,NY1:NX2,NY2` — scripted input helpers.

At startup, the player logs the resolved directories:

```text
[PATHS] company="..." product="..." data="..." streaming="..." persistent="..." cache="..." log="..."
```

## Unity `Application` Paths & Identity

`UnityObjectBridge` resolves and registers both standard and `_Injected` icalls for:

- `Application.dataPath` (`get_dataPath{,_Injected}`) — `<data_dir>` (forward-slash normalized).
- `Application.streamingAssetsPath` (`get_streamingAssetsPath{,_Injected}`) — `<data_dir>/StreamingAssets`.
- `Application.persistentDataPath` (`get_persistentDataPath{,_Injected}`)
- `Application.temporaryCachePath` (`get_temporaryCachePath{,_Injected}`)
- `Application.consoleLogPath` (`get_consoleLogPath{,_Injected}`)
- `Application.companyName` (`get_companyName{,_Injected}`)
- `Application.productName` (`get_productName{,_Injected}`)
- `Application.version` (`get_version{,_Injected}`)

### Identity Resolution & Sanitization

If the host does not call `UnityObjectBridge::set_app_identity(company, product, version)` before `register_icalls()`, `UnityObjectBridge` reads `<data_dir>/app.info` (line 1 = company, line 2 = product). Missing values fall back to `"Proscenia"` and the `data_dir` name (stripping a trailing `_Data` suffix, or parent folder when `data_dir` ends in `Data`, else `"App"`). Path components replace `< 0x20` and `/ \ : * ? " < > |` with `_`, trim leading/trailing spaces and trailing dots, and guard against `.` / `..`. All returned paths use `/` separators.

### Platform Defaults (`UnityObjectBridge::resolve_default_storage_paths`)

When `set_storage_dirs(persistent, cache, log_path)` leaves any entry empty, defaults follow public Unity documentation conventions:

| Platform | `persistentDataPath` | `temporaryCachePath` | `consoleLogPath` |
| --- | --- | --- | --- |
| macOS | `$HOME/Library/Application Support/<company>/<product>` | `$HOME/Library/Caches/<company>/<product>` | `$HOME/Library/Logs/<company>/<product>/Player.log` |
| iOS | `$HOME/Documents` | `$HOME/Library/Caches` | `<persistentDataPath>/Player.log` |
| Windows | `%USERPROFILE%/AppData/LocalLow/<company>/<product>` (fallback `%APPDATA%`) | `%LOCALAPPDATA%/Temp/<company>/<product>` | `<persistentDataPath>/Player.log` |
| Linux / Unix | `$XDG_CONFIG_HOME/unity3d/<company>/<product>` (fallback `$HOME/.config/unity3d/<company>/<product>`) | `$XDG_CACHE_HOME/<company>/<product>` (fallback `$HOME/.cache/<company>/<product>`) | `<persistentDataPath>/Player.log` |
| Android | Host-supplied `filesDir/persistent` via `set_storage_dirs()` | Host-supplied `cacheDir` via `set_storage_dirs()` | `<persistentDataPath>/Player.log` |

If required environment variables are unset or empty, paths fall back to `<temp_directory_path>/proscenia_runtime/<company>/<product>/{persistent,cache}` (or `<data_dir>/.proscenia_runtime` if `temp_directory_path` fails). `register_icalls()` ensures `persistentDataPath`, `temporaryCachePath`, and the parent directory of `consoleLogPath` exist (without creating an extra `/Saves` subdirectory).

## Offscreen `Camera.Render()` Support

`RenderBackend` provides optional virtual hooks `begin_offscreen_frame(width, height, clear)` and `end_offscreen_frame_readback(out_rgba)` for rendering a camera's `targetTexture` without touching the swapchain (e.g. save slot thumbnails rendered by a dedicated scene camera while a Save UI overlay is open):

- **`SdlGpuRenderBackend`** (desktop SDL3): dedicated RGBA8 `offscreen_target` + transfer readback.
- **`EglGlesRenderBackend`** (Android): dedicated `GL_RGBA8` texture + FBO + `glReadPixels` flipped top-down to match `SdlGpuRenderBackend`, wired via `obj_bridge->set_camera_render_callback(...)` in `tools/proscenia_tyranor_module` (`src/compat/tyranor/tyranor_jni.cpp`).
- **`NullRenderBackend`**: default no-op (`return false`).
