# LeanCLR (`mono-full`) PoC Results (macOS ARM64)

Date: 2026-12-21
Host: macOS ARM64, AppleClang `21.0.0`, CMake `4.4.3`, Ninja `1.13.2`
Upstream: `https://github.com/focus-creative-games/leanclr` branch `mono-full` commit `a448a57af98884d5706353ceb351b4ffe8efe32c` (built externally with `-DLEANCLR_HOST=NATIVE`, `LEANCLR_GC_DEBUG=ON`).

## Verified Checks

1. **Strict ABI & Symbol Isolation**:
   - `libproscenia_backend_leanclr.a` links only `proscenia_script_abi` + `libleanclr.a`; zero `proscenia::` symbols.
   - `libproscenia_engine.a` has zero references to `leanclr`, `MTL`, `Metal`, `AVAudio`, or `objc_msgSend`.
   - Default build (`build/`) remains zero-dependency when `PROSCENIA_LEANCLR_DIR` is unset.
   - `leanclr_icall_trampoline` avoids data-to-function-pointer casts and decodes `RtTypeSig::is_by_ref()` parameters as `PROSCENIA_VAL_PTR` (required for Unity 6000.x `ref`/`out` `ManagedSpanWrapper` interop).
2. **BCL Search Order Discovery**:
   - `lc_init` prioritizes `bcl_dir` before `managed_dir` so BCL icall signatures (e.g. `GCHandle::GetTargetHandle` `Int32` vs Unity 6.3 `IntPtr`) match LeanCLR `mono-4.5`.
3. **Real Managed Code Execution (No-JIT, `forbid_jit = true`)**:
   - `System.Int32.Parse("12345")` → `12345` (`PROSCENIA_VAL_I32`).
   - `create_object(System.Object)` + `retain_handle` + `resolve_handle` + `release_handle` → OK.
   - `Newtonsoft.Json.JsonConvert.SerializeObject("hello_proscenia")` → `status=0`, length `14`.
4. **Live `Naninovel.RuntimeInitializer` Passes All 19 Configurations (`icall_invokes=87`)**:
   - `UnitySynchronizationContext::InitializeSynchronizationContext()` → `status=0`.
   - `Naninovel.RuntimeInitializer::OnSubsystemRegistration()` → `status=0`.
   - `Naninovel.RuntimeInitializer::OnApplicationLoaded()` → `status=0`.
   - Loaded `naninovel/typecache` (`TextAsset`, `19,642` bytes) and deserialized `Naninovel.EngineTypes` (`19,639` bytes JSON after BOM strip) via `JsonUtility::FromJsonInternal`.
   - Cleared `UnityEngine.Object::.cctor`, `Object::Internal_CloneSingle_Injected` (`get_gc_handle_intptr` matching `UnmarshalUnityObject`), `DebugLogHandler::Internal_Log_Injected` (real C# logs routed into `proscenia::log_message`), `Awaitable::WireupNextFrameAndEndOfFrameCallbacks`, `Time::get_frameCount`/`get_time`/`get_unscaledDeltaTime`/`get_realtimeSinceStartup`, and `Application::get_platform`/`get_isPlaying`/`get_isEditor`.
   - **`Naninovel.ProjectConfigurationProvider` loaded and instantiated all 19 / 19 configuration classes** (`Engine`, `Audio`, `Backgrounds`, `Camera`, `Characters`, `ChoiceHandlers`, `CustomVariables`, `Input`, `Localization`, `ManagedText`, `Movies`, `ResourceProvider`, `ScriptPlayer`, `Scripts`, `Spawn`, `State`, `TextPrinters`, `UI`, `Unlockables`).
   - `ExecuteTasks[0..4]` + `Awaitable::OnUpdate()` pumped cleanly with zero unhandled exceptions (exit code `0`).
   - Next unmaterialized asset requested by Naninovel: **`naninovel/engineinitializationui` (`class_id=1`, `GameObject` prefab)**.
5. **Debug Tracing Tip**:
   - Building LeanCLR externally with `-DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-DDEBUG=1 -DNDEBUG=1"` enables exact missing-icall diagnostics (`Internal call invoker not implemented for method: ...`) without tripping upstream debug assertions; pass matching flags to `build-leanclr-dbg`.

---

## 2026-12-29 Multi-Backend Update

### 1. LeanCLR + Dynamic LeanAOT (`proscenia_backend_leanclr`)
- Added dynamic native AOT module loader (`--leanclr-aot-lib=<dylib>`) and build script [`tools/proscenia_leanaot_build.sh`](../tools/proscenia_leanaot_build.sh).
- Verified both `forbid_jit=1` rejection (`leanclr_aot_dynamic_forbid`) and `forbid_jit=0` load/exec (`leanclr_aot_dynamic_allow`) via CTest on `build-mac`.
- **Android / iOS feasibility audit**: Dynamic AOT `.so` pre-compilation is viable on Android (outside Play Store self-downloaded code restrictions, or bundled inside APKs), but requires a .NET SDK + NDK cross-toolchain per game assembly set. On iOS, App Store rules require static linking at submission time rather than loading external AOT dylibs.

### 2. ProsceniaWIRE (`il2cpp-wire`) AArch64 Dynarec JIT
- Integrated `wire_dllhost_set_jit_enabled(host, 0|1)` into `proscenia_backend_il2cpp_wire`, honoring `forbid_jit` (`--jit` / `--no-jit`; default enabled on W^X-capable targets, strictly disabled on iOS).
- Equal-work 400-frame `manosaba` `--perf-phases` benchmark (`ProsceniaWIRE` commit `d88bf98`, `api calls` `6,590,184` vs `6,578,867`, ±0.17%):
  - `boot_splash` `script_max`: `4,519.83 ms` → **`1,727.52 ms` (2.62x)**; `cpu_mean`: `26.69` → **`12.43 ms/f` (2.15x)**.
  - `loading` `script_max`: `6,785.73 ms` → **`2,735.56 ms` (2.48x)**; `cpu_mean`: `59.17` → **`31.89 ms/f` (1.86x)**.
  - Total 400f CPU (`cpu_mean × 400`): `17,172 ms` → **`8,864 ms` (1.94x)** (`blocks=68,098`, `links=54,909`, `inv=0`, `faults=0`).

### 3. MonoJIT (`proscenia_backend_mono`) & Live `Aokana` Trial
- Implemented `dlopen`-based MonoJIT backend (`src/script_backends/mono/`) linking only `proscenia_script_abi`, optional `libffi`, and `${CMAKE_DL_LIBS}`.
  - Enforces `forbid_jit != 0` → `PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN`.
  - Prioritizes open-source `Unity-Technologies/mono` (`libmonobdwgc-2.0.{dylib,so}` with optional Unity-Mono embedding hooks; helper [`tools/proscenia_unity_mono_build.sh`](../tools/proscenia_unity_mono_build.sh)), falling back to upstream `libmonosgen-2.0.{dylib,so}`.
  - Uses `libffi` closures (`ffi_closure_alloc` → `mono_add_internal_call`) to bridge registered host icalls dynamically, with enum unwrapping and `Vec2`/`Vec3`/`Vec4` float struct marshaling.
  - Verified by `mono_backend` CTest (`build` and `build-mac`, including real C callback `TestNs.Widget::Triple(14) == 42`).
- **Live `Aokana` (Unity `2018.2.19f1`, legacy `Mono/` layout) trial** on macOS ARM64 (`--frames=120 --skip-splash --silent --ignore-quit --perf-phases`; `SaveData/system.dat` and `Aokana_Data/system.dat` backed up, restored via `trap`, and verified identical with `cmp`):
  - Note: `github.com:443` returned TLS `SSL_ERROR_SYSCALL` preventing a live clone of `Unity-Technologies/mono`, so the trial used Homebrew open-source **`mono 6.14.1`** (`/opt/homebrew/opt/mono/lib/libmonosgen-2.0.dylib` + `lib/mono/4.5`).
  - **MonoJIT (`--backend=mono --jit`)**: After two focused compatibility fixes in `mono_backend.cpp` (making `mono_field_set_value_object` optional with fallback to `mono_field_set_value`, and guarding `mono_runtime_object_init` behind a zero-arg `.ctor` lookup for classes like `UnityEngine.Material`), `Aokana` initialized Mono 6.14.1, loaded assemblies and `libffi` icalls, materialized the `level0` scene (including `AudioMixer` and `GameObject`s), ran `EngineMain::Start` / `UIConf::OnDisable`, and reached frame 0 viewport setup (`[VIEWPORT] physical=2560x1440 canvas=1280x720`). It then aborted (`PLAYER_EXIT=134`) in `mono_invoke_method` when unconditionally calling `mono_object_unbox` on a non-valuetype return value (called from `clear_event_system_selection`), with two additional diagnostics:
    - Unresolved icall: `UnityEngine.Event::Internal_Create`.
    - BCL mismatch warning: `Your mono runtime and class libraries are out of sync. The out of sync library is: UnityEngine.AssetBundleModule.dll` (Homebrew Mono 6.14.1 BCL vs Unity 2018.2 managed assemblies).
  - **LeanCLR baseline (`--backend=leanclr`, 120 frames)**: Completed all `120` frames (`elapsed_ms=2135`, `perf_boot=5784.71 ms`, `level0` `359` GameObjects, `ui_quads=278`, `ui_texts=11`, `buttons=64`, `assemblies=11`, `method_invokes=43,350`, `icall_invokes=69,412`, `cpu_mean=4.24 ms/f`, `fps_cpu=297.8`, `script_p50=2.99 ms`, `script_max=27.18 ms`, `wall_p50=16.61 ms`, `fps_wall=60.2`), with remaining `SysPause.get_isRunning` `NullReferenceException` warnings and `[QUIT] ignored via --ignore-quit`.
