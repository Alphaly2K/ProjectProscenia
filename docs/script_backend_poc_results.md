# LeanCLR (`mono-full`) PoC Results (macOS ARM64)

Date: 2026-12-21
Host: macOS ARM64, AppleClang `21.0.0`, CMake `4.4.3`, Ninja `1.13.2`
Upstream: `https://github.com/focus-creative-games/leanclr` branch `mono-full` commit `a448a57af98884d5706353ceb351b4ffe8efe32c` (built externally with `-DCMAKE_BUILD_TYPE=Release -DLEANCLR_HOST=NATIVE` and `LEANCLR_GC_DEBUG=ON`, producing `2.7 MB` `libleanclr.a`).

## Verified Checks

1. **Strict ABI & Symbol Isolation**:
   - `libunitas_backend_leanclr.a` links only `unitas_script_abi` + `libleanclr.a`; `nm -u libunitas_backend_leanclr.a | grep -i 'unitas.*::'` returned empty (exit 1).
   - `libunitas_engine.a` has zero references to `leanclr`, `MTL`, `Metal`, or `objc_msgSend`.
   - Default build (`build/`) remains zero-dependency when `UNITAS_LEANCLR_DIR` is unset.
   - `leanclr_icall_trampoline` avoids casting data pointers through function pointers (safe for ARM64e PAC / strict ISO C++).
2. **No-JIT Enforcement**:
   - Initialized with `forbid_jit = true` (`UNITAS_SCRIPT_CAP_NO_JIT` advertised in `caps=0x7d`).
3. **Real Unity `6000.3.11f1` Win64 Mono Assemblies Loaded** (`AliceToPapaADV_1-0-0_Data/Managed`):
   - `mscorlib`, `Newtonsoft.Json`, `Assembly-CSharp`, `Elringus.Naninovel.Runtime`, `Live2D.Cubism`, `DOTween` — all OK under both search orders (`managed_dir` first and LeanCLR `mono-4.5` BCL first).
4. **Real Managed Code Execution (No-JIT Interpreter)**:
   - `System.Int32.Parse("12345")` → `12345` (`UNITAS_VAL_I32`).
   - `create_object(System.Object)` + `retain_handle` + `resolve_handle` + `release_handle` → OK.
   - `Newtonsoft.Json.JsonConvert.SerializeObject("hello_unitas")` → `status=0`, returned `System.String` of length `14` (`"\"hello_unitas\""`).
5. **Live Game Entry + C11 ABI Icall Trampoline**:
   - Invoked `Naninovel.RuntimeInitializer::OnApplicationLoaded` (`AfterSceneLoad` entry from `RuntimeInitializeOnLoads.json`).
   - First intercepted Unity icall: `UnityEngine.ResourcesAPIInternal::Load(argc=2, path="Naninovel/TypeCache")` crossed the pure C11 ABI cleanly (`icall_invokes=1`), returning `null`.
   - Next unimplemented trap (with full inner-exception + stack trace formatting): `System.TypeInitializationException ---> System.TypeInitializationException ---> System.NotSupportedException at UnityEngine.Object::.cctor`.
6. **Incremental GC**:
   - `collect_garbage(full=1)` via `leanclr_gc_begin` / `leanclr_gc_step` completed cleanly.

## Known Gaps (Next Work Items)

- Wire `IcallRegistry` + `AssetDatabase` behind the C11 ABI for the exact bootstrap icalls hit by `Naninovel.RuntimeInitializer` (starting with `UnityEngine.Object::.cctor`, `UnityEngine.ResourcesAPIInternal::Load`, and `ScriptableObject` deserialization for `Naninovel/TypeCache`).
- Add `LEANCLR_PGO_PROFILE` / `LEANCLR_GC_DEBUG` CMake parity check note if switching LeanCLR build configs.
- Add `HLSLcc` (MIT) to translate the 3,341 extracted `DXBC` shaders to Metal MSL.
- Add Vorbis decoding + `AVAudioEngine`/`miniaudio` behind `AudioBackend` for the 455 `FSB5` streams.
- Add `Purism Core` (MIT) for the 43 audited `Live2DCubismCore` P/Invokes.
