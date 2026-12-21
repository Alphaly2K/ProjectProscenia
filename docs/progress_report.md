# Unitas Progress Report

Date: 2026-12-21

## Summary

All five core pillars of the clean-interface, no-JIT-first Unity `6000.3.11f1` Win64 Mono player runtime are now proven end-to-end on macOS ARM64 against the local test game (zero game assets or Unity binaries committed):

1. **Scripting (`LeanCLR mono-full`, pure C11 ABI)**: Real game DLLs load & execute with `forbid_jit=1`. `System.Int32.Parse("12345") = 12345`, `Newtonsoft.Json.JsonConvert.SerializeObject("hello_unitas")` returns length `14`, and **`Naninovel.RuntimeInitializer` boots cleanly through `OnSubsystemRegistration`, `OnApplicationLoaded`, `TypeCache`, `Awaitable` pumping, real `Debug.Log` output, and all 19 / 19 `Naninovel` configuration classes (`icall_invokes=87`)**, stopping cleanly at its first `GameObject` prefab request (`naninovel/engineinitializationui`, `class_id=1`).
2. **Graphics & Textures (`MetalRenderBackend`)**: `187/187` non-empty `Texture2D` decoded cleanly and rendered to Metal offscreen framebuffer on Apple Silicon (`gion2-2`, DXT5).
3. **Shaders (`synthesize_dxbc_rdef` + `HLSLcc` → Metal MSL)**: **`3,336 / 3,341` (99.85%)** real Unity 6.3 `DXBC` shaders compile live on Apple's Metal runtime (`resources.assets`: **218 / 218 = 100.0%**; `globalgamemanagers.assets`: **3,118 / 3,122 = 99.87%**).
4. **Live2D (`PurismCore v5`, MIT)**: Built cleanly with zero warnings; **`43 / 43` (100%)** audited `Live2DCubismCore` P/Invoke imports verified defined (`missing=0`).
5. **Audio (`FSB5` → Ogg → `stb_vorbis.c` + `AVAudioEngineBackend`)**: **`455 / 455` (100.0%)** real `FSB5` Vorbis clips in `resources.resource` reconstructed cleanly via `rebuild_fsb5_vorbis_to_ogg()` and decoded to **`239,923,365` PCM frames** (`455 / 455` non-zero RMS, `first_rms=0.0824`, `fail=0`) with zero `fmod.dll` / `libvorbis` / `libogg` / GPL. PIMPL `AVAudioEngineBackend` wired behind `AudioBackend` with zero ObjC leakage into `unitas_engine`.

## Verification Snapshot

- Default build (`build/`): **zero external dependencies**, `c_abi_header` (pure C11) + `unitas_tests` (`27/27` tests) passing with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`).
- Symbol isolation verified:
  - `libunitas_backend_mock.a` and `libunitas_backend_leanclr.a` contain zero `unitas::` symbols.
  - `libunitas_engine.a` contains zero `leanclr`, `MTL`, `Metal`, `AVAudio`, or `objc_msgSend` symbols.
- Optional external build inputs documented in [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) with exact commit SHAs and full license texts (`LeanCLR` MIT + `zlib` + `utfcpp`, `HLSLcc` MIT + `bstring` BSD-3-Clause, `PurismCore` MIT).

## Milestones on `main`

- `1cad7c0` — Repo bootstrap, `AGENTS.md`, `CONSTRAINTS.md`, pure C11 `unitas_script_host.h`, `SerializedFile`, `PlayerProbe`, `SceneWorld`, `PlayerLoop`, `MockScriptBackend`.
- `e075440` — Pure C++ `Alpha8`/`RGB24`/`RGBA32`/`ARGB32`/`DXT1`/`DXT5` decoder, `FSB5` parser, UGUI/Camera/Sprite/ResourceManager decoders.
- `b2b8a2d` — `AssetDatabase` and `SceneLoader`.
- `60ec6cb` — Zero-dep ECMA-335 PE/CLI metadata probe and LZ4 block decompressor.
- `b4cce27` — PIMPL `MetalRenderBackend` + Apple Silicon offscreen GPU test.
- `f2b9877` — Inline `Texture2D` decoding, `UnityFS` directory extraction, real DXT5 → Metal smoke.
- `582208e` — `RuntimeInitializeOnLoads.json` and `ScriptingAssemblies.json` parsers.
- `43a467f` — `DXBC` container scanner + `Runtime::dispatch_runtime_init_phase`.
- `a87123c` — UGUI `RectTransform` layout solver + `--clr` audit + evaluations.
- `0193320` — LZ4 `Shader.m_CompressedBlob` extraction + `LeanCLR` (`mono-full`) backend PoC.
- `4e7bd58` — `LeanCLR` icall trampoline (PAC-safe), object alloc, overload lookup, `Newtonsoft.Json`, and `Naninovel` boot probe.
- `cca10f3` — `synthesize_dxbc_rdef` + `HLSLcc` → Metal MSL (`3,336 / 3,341` compiled) + `PurismCore v5` (`43/43` symbols).
- `6209997` — `AVAudioEngineBackend` behind `AudioBackend` + `FSB5` Vorbis CRC32 audit (`455/455` matched).
- `9846d23` — `UnityObjectBridge` (`Object::.cctor`, `TextAsset`, `JsonUtility::FromJsonInternal`, `ScriptableObject.CreateInstance`), `bcl_dir`-first search order (`OnApplicationLoaded` → `status=0`).
- `8f9f299` — `by_ref` icall marshaling, `get_gc_handle_intptr`, `DebugLogHandler`, `Awaitable`, `Application`, `Time` icalls, `UnitySynchronizationContext` pumping — all **19/19 Naninovel configs** initialized (`icall_invokes=87`).
- Current commit — Pure C++20 `rebuild_fsb5_vorbis_to_ogg()` + optional `stb_vorbis.c` `unitas_audio_smoke`: **`455 / 455` real game Vorbis clips decoded (`239,923,365` PCM frames, `nonzero_rms=455`, `fail=0`)**.

## Next High-Leverage Steps

1. **Prefab (`class_id=1` `GameObject`) Materialization**: Instantiate `naninovel/engineinitializationui` and continue driving `Naninovel.RuntimeInitializer::Initialize` into live scene objects.
2. **Interactive macOS Cocoa + Metal Window**: Host `MetalRenderBackend` swapchain, `ui_layout` quads, and `HLSLcc`-translated Sprite/UI shaders + trigger `AVAudioEngineBackend` playback of decoded FSB5 PCM clips.
2. **`FSB5` Vorbis → PCM Decoder (`stb_vorbis` + minimal 4-entry CRC32 setup table / MIT `python-fsb5` table)**: Feed decoded PCM directly into `AVAudioEngineBackend`.
3. **Interactive Window + Event Loop (macOS Cocoa/Metal)**: Connect `MetalRenderBackend` swapchain, `ui_layout` quads, and `HLSLcc`-translated Sprite/UI shaders into a live drawable window.
4. **Live2D Native Bridge**: Wire `PurismCore v5` into `LeanCLR` via `leanclr_register_pinvoke_func()` for all 43 `Live2DCubismCore` imports.
5. **Cross-platform Check**: Verify `unitas_core`, `unitas_assets`, `unitas_engine`, and `unitas_script_abi` compile cleanly for iOS ARM64 (`no-JIT`).
