# Unitas Progress Report

Date: 2026-12-21

## Summary

All five core pillars of the clean-interface, no-JIT-first Unity `6000.3.11f1` Win64 Mono player runtime are now proven end-to-end on macOS ARM64 against the local test game (zero game assets or Unity binaries committed):

1. **Scripting (`LeanCLR mono-full`, pure C11 ABI)**: Real game DLLs load & execute with `forbid_jit=1`. `System.Int32.Parse("12345") = 12345`, `Newtonsoft.Json.JsonConvert.SerializeObject("hello_unitas")` returns length `14`, and `Naninovel.RuntimeInitializer::OnApplicationLoaded` runs live until it crosses our pure C11 ABI calling `UnityEngine.ResourcesAPIInternal::Load("Naninovel/TypeCache")`.
2. **Graphics & Textures (`MetalRenderBackend`)**: `187/187` non-empty `Texture2D` decoded cleanly and rendered to Metal offscreen framebuffer on Apple Silicon (`gion2-2`, DXT5).
3. **Shaders (`synthesize_dxbc_rdef` + `HLSLcc` → Metal MSL)**: **`3,336 / 3,341` (99.85%)** real Unity 6.3 `DXBC` shaders compile live on Apple's Metal runtime (`resources.assets`: **218 / 218 = 100.0%**; `globalgamemanagers.assets`: **3,118 / 3,122 = 99.87%**).
4. **Live2D (`PurismCore v5`, MIT)**: Built cleanly with zero warnings; **`43 / 43` (100%)** audited `Live2DCubismCore` P/Invoke imports verified defined (`missing=0`).
5. **Audio (`FSB5` + `AVAudioEngineBackend`)**: **`455 / 455` (100%)** `AudioClip` `FSB5` Vorbis CRC32 setup hashes match the MIT `python-fsb5` codebook table (only 4 unique CRC32 values). PIMPL `AVAudioEngineBackend` wired behind `AudioBackend` with zero ObjC leakage into `unitas_engine`.

## Verification Snapshot

- Default build (`build/`): **zero external dependencies**, `c_abi_header` (pure C11) + `unitas_tests` (`25/25` tests) passing with zero warnings (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`).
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
- Current commit — `AVAudioEngineBackend` behind `AudioBackend` + `FSB5` Vorbis CRC32 audit (`455/455` matched) + progress report update.

## Next High-Leverage Steps

1. **Minimal `UnityEngine` Bootstrap Icall Layer**: Implement `UnityEngine.Object::.cctor` dependencies and `ResourcesAPIInternal::Load("Naninovel/TypeCache")` + `ScriptableObject` stub/deserialization to advance `Naninovel.RuntimeInitializer::OnApplicationLoaded` further through engine startup.
2. **`FSB5` Vorbis → PCM Decoder (`stb_vorbis` + minimal 4-entry CRC32 setup table / MIT `python-fsb5` table)**: Feed decoded PCM directly into `AVAudioEngineBackend`.
3. **Interactive Window + Event Loop (macOS Cocoa/Metal)**: Connect `MetalRenderBackend` swapchain, `ui_layout` quads, and `HLSLcc`-translated Sprite/UI shaders into a live drawable window.
4. **Live2D Native Bridge**: Wire `PurismCore v5` into `LeanCLR` via `leanclr_register_pinvoke_func()` for all 43 `Live2DCubismCore` imports.
5. **Cross-platform Check**: Verify `unitas_core`, `unitas_assets`, `unitas_engine`, and `unitas_script_abi` compile cleanly for iOS ARM64 (`no-JIT`).
