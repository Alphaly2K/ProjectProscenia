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
