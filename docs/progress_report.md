# Unitas Progress Report

Date: 2026-12-21

## Summary

All five core pillars of the clean-interface, no-JIT-first Unity `6000.3.11f1` Win64 Mono player runtime are proven end-to-end on macOS ARM64 against the local test game (zero game assets or Unity binaries committed) — **and the unified macOS `unitas_player` window now boots `Naninovel.Engine.Initialized == 1` on frame 3, plays the live `1_title` FSB5 Vorbis BGM via `AVAudioEngineBackend`, transitions `Clouds` → `CG-1-1` → `title` (upright top-down RGBA8) on a Retina `CAMetalLayer`, and clicking/triggering `New Game` (`TitleNewGameButton.OnButtonClick`) stops `1_title`, executes `Entry`, transitions to `backalley`, and loads the `Dialogue` text printer with zero errors/exceptions!**

1. **Scripting (`LeanCLR mono-full`, pure C11 ABI)**:
   - Fixed the `NativeScope` worker-thread starvation deadlock in `unitas_leanclr_poc` by yielding via managed `System.Threading.Thread.Sleep(5)` instead of raw `std::this_thread::sleep_for`, releasing LeanCLR's cooperative global execution lock so `Task.Run` / `ThreadPool` async IO completions execute cleanly.
   - Implemented **generic Unity `ManagedReferencesRegistry` v1/v2 (`[SerializeReference]`)** deserialization across the pure C11 ABI (`leanclr_backend.cpp` + `unity_object_bridge.cpp`), making **all 19 / 19 `Naninovel` configuration assets byte-exact** (`BackgroundsConfiguration` `775 fields / 5,140 B`, `CharactersConfiguration` `216 fields / 4,156 B`, `ChoiceHandlersConfiguration` `35 fields / 2,108 B`, `TextPrintersConfiguration` `199 fields / 3,396 B`), **`UniversalRenderPipelineGlobalSettings` (`179 fields / 2,700 B`)**, and **`Naninovel.Script` (`Title`: `501 fields / 4,020 B`)** byte-exact.
   - Fixed `AsyncInstantiateOperation<T>.m_Result` typed `T[]` array creation, `Transform::GetChild_Injected` / `get_root_Injected` Unity 6.3 `IntPtr` marshaling, `GameObject::GetComponentsInternal_Injected`, `Canvas`/`CanvasGroup`, `RectOffset`, `GUIStyle`/`GUIStyleState`, `Event`, `Texture2D` builtins, `ResourcesAPIInternal::{LoadAsyncInternal_Injected,FindShaderByName_Injected}`, `AnimationCurve`, `Mesh`, `MeshFilter`, `Renderer`, `Material`/`Texture` getters, `Application::get_systemLanguage`, and POSIX `Interop/Kernel32::GetTimeZoneInformation`.
   - **Verified live result (`build-purism`)**: **`Naninovel.Engine.Initialized = 1`** (`initializing=0`, `Initialize(3).IsCompleted=1`, `ExecuteTasks[3]`), **`assemblies=21`, `method_invokes=4,001`, `icall_invokes=6,041`**, all 23/23 UI prefabs loaded (`TitleUI`, `CGGalleryUI`, `BacklogUI`, `SaveLoadUI`, `SettingsUI`, ...), `TitleScreen.Enter()` executed `Title` script live (`naninovel/audio/1_title` `class_id=83`, `Background`/`CG` actors created, `naninovel/backgrounds/cg/cg-1-1` & `title` `class_id=28` loaded), **0 missing icalls, 0 missing P/Invokes, 0 async exceptions**.
2. **Graphics, Window & Textures (`MetalRenderBackend`)**: `187/187` non-empty `Texture2D` decoded cleanly. Offscreen Metal smoke (`gion2-2`, DXT5) and live **macOS Cocoa `NSWindow` + `CAMetalLayer` presentation (`tools/unitas_window_smoke`, Retina `1920x1080`)** verified on the exact `Title` script textures: **`CG-1-1`** (`2048x1401` RGB24, `12/12` drawables, `176ms`) and **`title`** (`2048x1152` DXT1, `12/12` drawables, `187ms`).
3. **Shaders (`synthesize_dxbc_rdef` + `HLSLcc` → Metal MSL)**: **`3,336 / 3,341` (99.85%)** real Unity 6.3 `DXBC` shaders compile live on Apple's Metal runtime (`resources.assets`: **218 / 218 = 100.0%**; `globalgamemanagers.assets`: **3,118 / 3,122 = 99.87%**).
4. **Live2D (`PurismCore v5`, MIT)**: Built cleanly with zero warnings; **43 / 43 (100%)** `Live2D.Cubism.Core.Unmanaged.CubismCoreDll` P/Invokes verified live from managed `Live2D.Cubism.dll`: **`GetVersion() = 0x05010000`**, **`GetLatestMocVersion() = 0x00000006`**.
5. **Audio (`FSB5` → Ogg → `stb_vorbis.c` + `AVAudioEngineBackend`)**: **`455 / 455` (100.0%)** real `FSB5` Vorbis clips decoded (`239,923,365` PCM frames, `first_rms=0.0824`, `fail=0`) with zero `fmod.dll` / `libvorbis` / `libogg` / GPL. Added `--play-ms` to `tools/unitas_audio_smoke`: verified live PCM voice submission on `AVAudioEngineBackend` (`ok=1`, `voice=1`, `active=1`, `48000 Hz`, 2ch, `299,712` frames).
6. **iOS ARM64 Cross-Compile (`iphoneos26.5`, target iOS 15.0+, deferred for now)**: All 6 static libraries already verified building cleanly with zero warnings (~872 KB total) and zero JIT symbols (`mprotect`/`mmap`/`MAP_JIT`/`dlopen`/`dlsym`).

## Verification Snapshot

- Default build (`build/`): **zero external dependencies**, `c_abi_header` (pure C11) + `unitas_tests` (**30/30 tests**) passing with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`).
- LeanCLR build (`build-leanclr/`): `c_abi_header` + `unitas_tests` (**30/30 tests**) passing with zero warnings.
- Unified player build (`build-player/`, `LeanCLR` + `PurismCore v5` + `Metal` + `AVAudioEngine` + `stb_vorbis`): zero warnings; `Title` (`120` frames, `1_title` BGM voice `44100 Hz 2ch 3,528,512 frames`, `Clouds` → `CG-1-1` → `title`, `icall_invokes=7,386`, 0 errors) and `New Game` → `Entry` (`600` frames, `1_title` stopped, `backalley` DXT5 + `vn-warning` + `Dialogue` prefab loaded, `method_invokes=33,685`, `icall_invokes=15,357`, 0 errors).
- Audio playback build (`build-audio/`): duplicate `libunitas_core.a` linker warning fixed; `avaudio_play: ok=1 voice=1 active=1`.
- Symbol isolation verified: `engine_isolated=ok`, `backend_isolated=ok`, `mock_isolated=ok`.
- Optional external build inputs documented in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) with exact commit SHAs and full license texts. Local `LeanCLR` ECMA-335 patches documented in [leanclr_patches.md](leanclr_patches.md).

## Milestones on `main`

- `1cad7c0..bf83295` — Bootstrap, strict C11 `script_abi`, `SerializedFile` v17–v22+, texture/FSB5/LZ4/UGUI decoders, `AssetDatabase`, `SceneLoader`, `MetalRenderBackend`, `AVAudioEngineBackend`, `HLSLcc` (`3,336/3,341` MSL compile), `stb_vorbis` (`455/455` Vorbis decode), initial `LeanCLR` + `UnityObjectBridge`.
- `1e079e1` — Metadata-driven `MonoBehaviour`/`ScriptableObject` deserializer + 2 upstream `LeanCLR` ECMA-335 fixes (21/21 `Naninovel` services constructed).
- `71ef9b3` — `create_object_array`, upgraded `SimpleJsonPopulator`, POSIX aligned allocator, `NativeInputSystem`, `Camera`/`Screen`/`AudioMixer`/`VideoPlayer`/`AudioSource` icalls, `Interop/Kernel32` + `Interop/NtDll` POSIX shims (`InputActionAsset` 813 fields).
- `2cde004` — Optional `PurismCore v5` P/Invoke bridge (`43/43` managed `CubismCoreDll` imports verified live).
- `90dd644` — `MetalRenderBackend::attach_native_layer` (`CAMetalLayer`) + macOS `unitas_window_smoke`, `build-ios` ARM64 verification, mock-backend C11 ABI contract test (28/28 tests).
- `a8ce8b0` — Built-in struct private field serialization, `LeanCLR` host logger wiring, `Awaitable.SetSynchronizationContext`, dynamic URP asset materialization, `CameraManager.SetupCamerasForURP()` passed (`icall_invokes=796`).
- `819baee` — `NativeScope` yield fix (`Thread.Sleep`), `ManagedReferencesRegistry` v1/v2 (`[SerializeReference]`), `Naninovel.Engine.Initialized == 1` + live `Title` script execution (`icall_invokes=6,041`, 0 errors), `CG-1-1` & `title` live Metal window smoke, `AVAudioEngineBackend` live FSB5 Vorbis playback smoke.
- Current commit — Unified `tools/unitas_player` (`LeanCLR` + `PurismCore v5` + `CAMetalLayer` + `AVAudioEngineBackend` + `stb_vorbis`), `UnityObjectBridge` audio/texture callbacks + `invoke_behaviour_method`, `AudioSource`/`AudioClip`/`Renderer`/`Material` keyword/`CanvasGroup`/`GameObject::GetComponent{,InParent,InChildren}_Injected` icalls, `Time::{get,set}_timeScale`, `lc_find_method` parent-class walk + `format_exception_err` `trace_ips`/`ToString()` fix, **fixed upside-down rendering by flipping Unity bottom-up `Texture2D` rows in `AssetDatabase::decode_texture_rgba8`** (locked down by `assets.database_texture_flips_unity_bottom_up` and `render.metal_top_down_orientation`, 30/30 tests).

## Next High-Leverage Steps

1. **Advance `Entry` past `vn-warning` / `Dialogue` into Chapter 1 (`Live2D` + voice)**: Wire `Space`/mouse click into `ContinueInput` and log/render live `TextMeshProUGUI` dialogue + `TitleUI`/`Dialogue` `RectTransform` sprites using `solve_rect_transform()`.
2. **Real `Sprite` UV Decoding & UI Quad Rendering**: Decode `class_id=213` `Sprite` bottom-left UV rects into top-left Metal UVs and composite `TitleUI` / `Dialogue` UI layers above the background texture.
3. **Remaining `partial` Deserializers**: Fix `RectOffset` class field deserialization on `GridLayoutGroup`/`HorizontalLayoutGroup`/`VerticalLayoutGroup` (`36/52 B`), plus `TextMeshProUGUI` (`m_TextPreprocessor`).
4. *(Deferred)* iOS ARM64 `LeanCLR` + `PurismCore v5` cross-compile and minimal SwiftUI/UIKit host shell.
