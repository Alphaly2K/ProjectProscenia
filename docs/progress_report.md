# Unitas Progress Report

Date: 2026-12-21

## Summary

All five core pillars of the clean-interface, no-JIT-first Unity `6000.3.11f1` Win64 Mono player runtime are proven end-to-end on macOS ARM64 against the local test game (zero game assets or Unity binaries committed) — **and the real commercial game now finishes full engine boot (`Naninovel.Engine.Initialized == 1` on frame 3), loads all 23/23 UI prefabs, deserializes and executes the real `Title` script (`501 fields / 4,020 B`), and loads `1_title` BGM + `cg-1-1` + `title` CG textures with zero errors, zero missing icalls, zero missing P/Invokes, and zero async exceptions!**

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

- Default build (`build/`): **zero external dependencies**, `c_abi_header` (pure C11) + `unitas_tests` (**28/28 tests**) passing with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`).
- LeanCLR build (`build-leanclr/`): `c_abi_header` + `unitas_tests` (**28/28 tests**) passing with zero warnings.
- LeanCLR + PurismCore v5 build (`build-purism/`): zero warnings; **`Naninovel.Engine.Initialized == 1`**, `Title` script live execution (`icall_invokes=6,041`, 0 errors/exceptions), `LIVE2D` `0x05010000` / `moc=0x00000006`.
- Audio playback build (`build-audio/`): `avaudio_play: ok=1 voice=1 active=1 rate=48000 ch=2 frames=299712`, `audio_smoke: total=1 decoded_ok=1 nonzero_rms=1 fail=0`.
- Symbol isolation verified: `engine_isolated=ok`, `purism_isolated=ok`, `mock_isolated=ok`.
- Optional external build inputs documented in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) with exact commit SHAs and full license texts. Local `LeanCLR` ECMA-335 patches documented in [leanclr_patches.md](leanclr_patches.md).

## Milestones on `main`

- `1cad7c0..bf83295` — Bootstrap, strict C11 `script_abi`, `SerializedFile` v17–v22+, texture/FSB5/LZ4/UGUI decoders, `AssetDatabase`, `SceneLoader`, `MetalRenderBackend`, `AVAudioEngineBackend`, `HLSLcc` (`3,336/3,341` MSL compile), `stb_vorbis` (`455/455` Vorbis decode), initial `LeanCLR` + `UnityObjectBridge`.
- `1e079e1` — Metadata-driven `MonoBehaviour`/`ScriptableObject` deserializer + 2 upstream `LeanCLR` ECMA-335 fixes (21/21 `Naninovel` services constructed).
- `71ef9b3` — `create_object_array`, upgraded `SimpleJsonPopulator`, POSIX aligned allocator, `NativeInputSystem`, `Camera`/`Screen`/`AudioMixer`/`VideoPlayer`/`AudioSource` icalls, `Interop/Kernel32` + `Interop/NtDll` POSIX shims (`InputActionAsset` 813 fields).
- `2cde004` — Optional `PurismCore v5` P/Invoke bridge (`43/43` managed `CubismCoreDll` imports verified live).
- `90dd644` — `MetalRenderBackend::attach_native_layer` (`CAMetalLayer`) + macOS `unitas_window_smoke`, `build-ios` ARM64 verification, mock-backend C11 ABI contract test (28/28 tests).
- `a8ce8b0` — Built-in struct private field serialization, `LeanCLR` host logger wiring, `Awaitable.SetSynchronizationContext`, dynamic URP asset materialization, `CameraManager.SetupCamerasForURP()` passed (`icall_invokes=796`).
- Current commit — `NativeScope` yield fix (`Thread.Sleep`), `ManagedReferencesRegistry` v1/v2 (`[SerializeReference]`), `ResourcesAPIInternal::LoadAsyncInternal_Injected`, `RectOffset`/`GUIStyle`/`GUIStyleState`/`Event`/`Texture2D`/`AnimationCurve`/`Mesh`/`MeshFilter`/`Renderer`/`Canvas`/`CanvasGroup`/`Transform` hierarchy/`GetTimeZoneInformation` icalls, **`Naninovel.Engine.Initialized == 1` + live `Title` script execution (`icall_invokes=6,041`, 0 errors)**, `CG-1-1` & `title` live Metal window smoke, `AVAudioEngineBackend` live FSB5 Vorbis playback smoke.

## Next High-Leverage Steps

1. **Drive Interactive Player Loop (`unitas_player`)**: Combine `LeanCLR` (`Naninovel.Engine.Initialized == 1` + `Title` script) with `unitas_window_smoke`'s `CAMetalLayer` Metal window + `AVAudioEngineBackend` so real `AudioSource.Play()` / `Background` (`CG-1-1`, `title`) / `TitleUI` actually render and play live in one window!
2. **Materialize Real `AudioSource` / `Mesh` / `Sprite` / `RectTransform` Data**: Hook `AudioClip` FSB5 lookup → `rebuild_fsb5_vorbis_to_ogg()` → `stb_vorbis` → `AVAudioEngineBackend::play_pcm_s16()`, and submit `Background` actor `Mesh`/`Material`/`Texture2D` + `TitleUI` `ui_layout` quads to `RenderBackend::draw_quad()`.
3. **Interactive Input Forwarding**: Route macOS `NSEvent` mouse/keyboard events into `NativeInputSystem` / `InputManager` so clicking `New Game` on `TitleUI` advances into Chapter 1 (`Live2D` + dialogue + voice!).
4. **Remaining `partial` Deserializers**: Fix `RectOffset` class field deserialization on `GridLayoutGroup`/`HorizontalLayoutGroup`/`VerticalLayoutGroup` (`36/52 B`), plus `TextMeshProUGUI` (`m_TextPreprocessor`).
5. *(Deferred)* iOS ARM64 `LeanCLR` + `PurismCore v5` cross-compile and minimal SwiftUI/UIKit host shell.
