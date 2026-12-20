# Unitas Autonomous Progress Report

Date: 2026-12-20

## Summary

`unitas` now has an enforced pure-C11 script host ABI, strict Wine-style project constraints, a complete Unity `6000.3.11f1` asset/manifest/CLR inspection pipeline verified against the local test game (zero game assets committed), a pure-C++ DXT1/DXT5 decoder, an FSB5 audio bank parser, a bounds-checked LZ4 block decompressor + `UnityFS` directory extractor, a real `AssetDatabase` + `SceneLoader`, a UGUI `RectTransform` layout solver, a working offscreen **Metal** 2D backend rendering real DXT5 textures from the game on Apple Silicon, and a verified **LeanCLR (`mono-full`)** evaluation.

## Milestones Committed (`main`)

1. `1cad7c0` — Repo bootstrap, `AGENTS.md`, `CONSTRAINTS.md`, `THIRD_PARTY_NOTICES.md`, pure C11 `unitas_script_host.h`, `core`, `SerializedFile` v17–v22+, `PlayerProbe` (fixed `read_file_prefix` for >64 KB PE headers), Unity 6.3 `Texture2D` offset fix, `SceneWorld`, `PlayerLoop`, `IcallRegistry`, `MockScriptBackend` (verified zero `unitas::` symbol references).
2. `e075440` — Pure C++ `Alpha8`/`RGB24`/`RGBA32`/`ARGB32`/`DXT1`/`DXT5` texture decoder, `FSB5` parser, `RectTransform`/`Canvas`/`CanvasGroup`/`Camera`/`MonoBehaviour`/`Sprite`/`BuildSettings`/`ResourceManager` decoders.
3. `b2b8a2d` — `AssetDatabase` (multi-entry `ResourceManager`, renamed patch `.resS` fallback, bounded streaming reads) and `SceneLoader`.
4. `60ec6cb` — Zero-dependency ECMA-335 PE/CLI metadata probe (`--clr-audit` / `--clr`) and pure C++ LZ4 block decompressor.
5. `b4cce27` — PIMPL `MetalRenderBackend` (`src/render/metal/metal_render_backend.mm`) + Apple Silicon offscreen GPU test.
6. `f2b9877` — Inline `Texture2D` decoding, full `UnityFS` directory/block extraction, and `unitas_render_smoke` (real DXT5 `.resS` texture → Metal GPU → readback verification).
7. `582208e` — `RuntimeInitializeOnLoads.json` and `ScriptingAssemblies.json` parsers + `--boot-plan`.
8. `43a467f` — `DXBC` shader container scanner (`--shaders`) + C-ABI `Runtime::dispatch_runtime_init_phase`.
9. Current commit — `ui_layout` (`RectTransform` solver + `CanvasGroup` alpha + `submit_ui_quads`), `--clr` P/Invoke dump, `docs/leanclr_evaluation.md`, `docs/live2d_pinvoke_audit.md`, and this report.

## Verified Metrics on Local Unity `6000.3.11f1` Test Game

- `PlayerProbe`: `windows`, `bits=64`, `backend=mono`, `version=6000.3.11f1`, `mono_bleeding_edge=yes`, `153` DLLs, `2` native plugins (`Live2DCubismCore.dll`, `lib_burst_generated.dll`)
- `level0` via `SceneLoader`: `resources=825`, `go=3`, `tr=3`, `cam=1`, `behaviours=3`, **`unresolved=0`**, **`errors=0`**
- `globalgamemanagers.assets`: `3,714 / 3,714` `MonoScript` (41 assemblies), `48 / 48` streamed `Texture2D`
- `resources.assets`: `1,612 / 1,612` `RectTransform`, `34 / 34` `Canvas`, `46 / 46` `CanvasGroup`, `172 / 172` `Sprite`, `2,710 / 2,710` `MonoBehaviour` headers, `9 / 9` `TextAsset`, `187 / 187` non-empty `Texture2D` (5 skipped are `0x0` dynamic font placeholders), **`455 / 455` `AudioClip` + `FSB5` Vorbis streams**
- `yejiang-sharedassets0.assets`: `4 / 4` streamed `Texture2D` (via renamed sidecar `.resS` fallback)
- ECMA-335 CLI audit: `153 / 153` DLLs (`150` `v4.0.30319`, `3` `v2.0.50727`), **`11,537` total `InternalCall` methods** (`UnityEngine.CoreModule`: 3,968; `mscorlib`: 625)
- Real DXT5 → Metal GPU smoke: `gion2-2` (`300x300` DXT5) rendered to `256x256` target (`nonzero_bytes=110398`, `hash=0x40480d9145c0af5e`)
- Real shader discovery: `resources.assets` (20/20) and `globalgamemanagers.assets` (35/39) embed **LZ4-compressed `DXBC`** blobs (0 DXIL) — ready for `Shader.compressedBlob` parser + HLSLcc.
- `RuntimeInitializeOnLoads.json`: 116 hooks across 5 phases; game boots via `Naninovel.RuntimeInitializer::OnApplicationLoaded` (`AfterSceneLoad`).

## Next High-Leverage Steps

1. **Integrate `LeanCLR` (`mono-full`)** as `src/script_backends/leanclr/` behind `unitas_script_host.h` (fetch tarball / clone when GitHub bandwidth is faster; record MIT license & exact commit in `THIRD_PARTY_NOTICES.md`). Validate macOS/iOS ARM64 build + `Newtonsoft.Json.dll` + `Elringus.Naninovel.Runtime.dll`.
2. **Parse `Shader.m_CompressedBlob`** (LZ4) so all 59 shaders decompress into full `DXBC`, then wire `HLSLcc` (MIT) → Metal MSL compilation.
3. **Minimal `UnityEngine` managed API surface** (starting with CoreModule + UI + TextMeshPro + InputLegacy/InputSystem subset required by `Naninovel.RuntimeInitializer`).
4. **Audio playback**: integrate Vorbis decoder (from FSB5 sub-streams) + `AVAudioEngine` / `miniaudio` behind `AudioBackend`.
5. **Live2D**: integrate `Purism Core` (MIT) binding the 43 audited `csm*` functions.
