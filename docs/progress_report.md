# Unitas Progress Report

Date: 2026-12-21

## Summary

All five core pillars of the clean-interface, no-JIT-first Unity `6000.3.11f1` Win64 Mono player runtime are proven end-to-end on macOS ARM64 against the local test game (zero game assets or Unity binaries committed), and all core/engine/Metal/AVAudio libraries now cross-compile cleanly for **iOS ARM64 (`iphoneos26.5`, no-JIT)**:

1. **Scripting (`LeanCLR mono-full`, pure C11 ABI)**: Real game DLLs load & execute with `forbid_jit=1` and zero missing icalls or P/Invokes during boot (`assemblies=16`, `icall_invokes=310`). All **21 / 21 `Naninovel` engine services construct and register in `Engine.Services`** (`StateManager` through `SpawnManager`); `ResourceProviderManager` creates all `3 / 3` providers and completes on `Awaitable.OnUpdate()` once `Awaitable.SetSynchronizationContext` is wired; `StateManager` writes `Settings.json` via POSIX `Interop/Kernel32` + `Interop/NtDll` shims. **14+ real Unity `6000.3.11f1` `MonoBehaviour`/`ScriptableObject` classes deserialize byte-exact** (including `InputActionAsset` — **813 fields, 9,784 / 9,784 bytes**). Remaining boot blocker: `Naninovel.Engine.Initialized` remains `0` (`initializing=1`) after `StateManager` writes `Settings.json` (`ICALL#309 Application::get_platform`).
2. **Graphics, Window & Textures (`MetalRenderBackend`)**: `187/187` non-empty `Texture2D` decoded cleanly. Offscreen Metal smoke (`gion2-2`, DXT5) and live **macOS Cocoa `NSWindow` + `CAMetalLayer` presentation (`tools/unitas_window_smoke`, Retina `1920x1080`, `CG-9-2` `2048x1401`, 12/12 drawables in 206 ms)** both pass with zero warnings. `MetalRenderBackend` exposes optional `attach_native_layer(void* ca_metal_layer)` using only `Metal` + `QuartzCore` + `CoreGraphics` + `Foundation` (zero AppKit/UIKit in `unitas_render_metal`).
3. **Shaders (`synthesize_dxbc_rdef` + `HLSLcc` → Metal MSL)**: **`3,336 / 3,341` (99.85%)** real Unity 6.3 `DXBC` shaders compile live on Apple's Metal runtime (`resources.assets`: **218 / 218 = 100.0%**; `globalgamemanagers.assets`: **3,118 / 3,122 = 99.87%**).
4. **Live2D (`PurismCore v5`, MIT)**: Built cleanly with zero warnings; **43 / 43 (100%)** `Live2D.Cubism.Core.Unmanaged.CubismCoreDll` P/Invokes bridged in `src/script_backends/leanclr/purism_pinvoke_bridge.cpp`. Verified live from managed `Live2D.Cubism.dll`: **`CubismCoreDll.GetVersion() = 0x05010000`**, **`GetLatestMocVersion() = 0x00000006`**.
5. **Audio (`FSB5` → Ogg → `stb_vorbis.c` + `AVAudioEngineBackend`)**: **`455 / 455` (100.0%)** real `FSB5` Vorbis clips in `resources.resource` reconstructed cleanly via `rebuild_fsb5_vorbis_to_ogg()` and decoded to **`239,923,365` PCM frames** (`455 / 455` non-zero RMS, `first_rms=0.0824`, `fail=0`) with zero `fmod.dll` / `libvorbis` / `libogg` / GPL. PIMPL `AVAudioEngineBackend` wired behind `AudioBackend` with zero ObjC leakage into `unitas_engine`.
6. **iOS ARM64 Cross-Compile (`iphoneos26.5`, target iOS 15.0+)**: All 6 static libraries build cleanly with zero warnings (~872 KB total core+assets+engine+metal+avaudio), strict pure C11 `unitas_script_host.h` verified with `iphoneos` Clang, and zero `mprotect`/`mmap`/`MAP_JIT`/`dlopen`/`dlsym` symbols.

## Verification Snapshot

- Default build (`build/`): **zero external dependencies**, `c_abi_header` (pure C11) + `unitas_tests` (**28/28 tests**) passing with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`).
- LeanCLR build (`build-leanclr/`): `c_abi_header` + `unitas_tests` (**28/28 tests**) passing with zero warnings.
- LeanCLR + PurismCore v5 build (`build-purism/`): zero warnings; live `Live2D.Cubism` P/Invoke verified (`0x05010000`, `moc=0x00000006`).
- iOS ARM64 build (`build-ios/`): 33/33 targets, zero warnings, `ios_c11_abi_header=ok`, `ios_nojit_symbols=ok`.
- Symbol isolation verified:
  - `libunitas_backend_mock.a` and `libunitas_backend_leanclr.a` (with and without PurismCore) contain zero `unitas::` symbols.
  - `libunitas_engine.a` contains zero `leanclr`, `csm[A-Z]`, `MTLCreateSystemDefaultDevice`, `AppKit`, or `UIKit` symbols.
  - `build-ios/libunitas_render_metal.a` contains zero `AppKit`, `UIKit`, `NSWindow`, or `NSView` symbols.
- Optional external build inputs documented in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) with exact commit SHAs and full license texts (`LeanCLR` MIT + `zlib` + `utfcpp`, `HLSLcc` MIT + `bstring` BSD-3-Clause, `PurismCore` MIT, `stb_vorbis.c` MIT/Unlicense, `python-fsb5` MIT). Local `LeanCLR` ECMA-335 patches documented in [leanclr_patches.md](leanclr_patches.md).

## Milestones on `main`

- `1cad7c0..bf83295` — Bootstrap, strict C11 `script_abi`, `SerializedFile` v17–v22+, texture/FSB5/LZ4/UGUI decoders, `AssetDatabase`, `SceneLoader`, `MetalRenderBackend`, `AVAudioEngineBackend`, `HLSLcc` (`3,336/3,341` MSL compile), `stb_vorbis` (`455/455` Vorbis decode), initial `LeanCLR` + `UnityObjectBridge`.
- `1e079e1` — Metadata-driven `MonoBehaviour`/`ScriptableObject` deserializer + `is_instance_of_type`, `get_object_class`, `get_serializable_fields`, `set_field_data`, `set_field_list_or_array` C11 ABI hooks + 2 upstream `LeanCLR` ECMA-335 fixes (21/21 `Naninovel` services constructed, 14+ byte-exact classes).
- `71ef9b3` — `create_object_array`, upgraded `SimpleJsonPopulator`, POSIX aligned allocator (`UnsafeUtility`), `NativeInputSystem`, `Camera`/`Screen`/`AudioMixer`/`VideoPlayer`/`AudioSource` icalls, `Interop/Kernel32` + `Interop/NtDll` POSIX shims (`InputActionAsset` 813 fields, `Settings.json` written).
- `2cde004` — Optional `PurismCore v5` P/Invoke bridge (`43/43` managed `Live2D.Cubism.Core.Unmanaged.CubismCoreDll` imports verified live: `0x05010000`, `moc=0x00000006`).
- Current commit — `MetalRenderBackend::attach_native_layer` (`CAMetalLayer`) + macOS `unitas_window_smoke` (`1920x1080` Retina, 12/12 drawables), `build-ios` ARM64 cross-compile verification (`iphoneos26.5`, 33/33 targets, zero JIT symbols), mock-backend C11 ABI contract test (`reflection_fields_and_object_array_contract`, 28/28 tests).

## Next High-Leverage Steps

1. **Resolve `Naninovel.Engine.Initialized == 1`**: Diagnose why `StateManager` pauses with `initializing=1` right after `ICALL#309 Application::get_platform` (`Settings.json` written) — wire `Awaitable.SetSynchronizationContext` + frame 1 start cleanly in `unitas_leanclr_poc` and trace the pending `Task`/`Awaitable` continuation inside `StateManager` (black-box / `LeanCLR` runtime tracing only).
2. **Complete Remaining Partial `MonoBehaviour` Deserializers**: Handle `customData` (`BackgroundsConfiguration`, `CharactersConfiguration`, `ChoiceHandlersConfiguration`, `TextPrintersConfiguration`), plus the final 16 bytes of `CameraConfiguration` / `RawImage` (68/84 B) and `m_UIToolkitInterop` on `EventSystem`.
3. **Interactive Player Integration**: Feed `SceneLoader` / `ui_layout` quads + decoded sprites/fonts + `HLSLcc`-translated shaders into `unitas_window_smoke` alongside `AVAudioEngineBackend` playback of decoded `FSB5` Vorbis clips.
4. **iOS App Shell & LeanCLR iOS Build**: Cross-compile `LeanCLR` (`mono-full`) + `PurismCore v5` for `iphoneos26.5` ARM64 and smoke-test inside a minimal SwiftUI/UIKit `CAMetalLayer` host.
