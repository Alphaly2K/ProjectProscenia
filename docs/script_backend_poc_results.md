# LeanCLR (`mono-full`) PoC Results (macOS ARM64)

Date: 2026-12-21
Host: macOS ARM64, AppleClang `21.0.0`, CMake `4.4.3`, Ninja `1.13.2`
Upstream: `https://github.com/focus-creative-games/leanclr` branch `mono-full` commit `a448a57af98884d5706353ceb351b4ffe8efe32c` (built externally with `-DCMAKE_BUILD_TYPE=Release -DLEANCLR_HOST=NATIVE` and `LEANCLR_GC_DEBUG=ON`, producing `2.7 MB` `libleanclr.a`).

## Verified Checks

1. **Strict ABI & Symbol Isolation**:
   - `libunitas_backend_leanclr.a` links only `unitas_script_abi` + `libleanclr.a`; zero `unitas::` symbols.
   - `libunitas_engine.a` has zero references to `leanclr`, `MTL`, `Metal`, `AVAudio`, or `objc_msgSend`.
   - Default build (`build/`) remains zero-dependency when `UNITAS_LEANCLR_DIR` is unset.
   - `leanclr_icall_trampoline` avoids casting data pointers through function pointers (safe for ARM64e PAC / strict ISO C++).
   - Pure C11 ABI (`unitas_script_host.h`) remains strict C11 with optional `set_field_ptr`, `get_field_ptr`, `create_byte_array`, `create_object_from_type`, `set_field_object`, and `create_string_array` hooks.
2. **BCL Search Order Discovery (Critical)**:
   - Unity `6000.3.11f1`'s `mscorlib.dll` differs in `GCHandle::GetTargetHandle` signature (`IntPtr` vs LeanCLR `mono-4.5` `Int32`).
   - `lc_init` now prioritizes `bcl_dir` **before** `managed_dir`, resolving `WeakReference<T>` / `PoolManager::Register` / `AwaitableAsyncMethodBuilder::Start` cleanly.
3. **Real Managed Code Execution (No-JIT, `forbid_jit = true`)**:
   - `System.Int32.Parse("12345")` → `12345` (`UNITAS_VAL_I32`).
   - `create_object(System.Object)` + `retain_handle` + `resolve_handle` + `release_handle` → OK.
   - `Newtonsoft.Json.JsonConvert.SerializeObject("hello_unitas")` → `status=0`, returned `System.String` of length `14`.
4. **Live `Naninovel.RuntimeInitializer::OnApplicationLoaded` Returns `status=0`**:
   - Cleared `UnityEngine.Object::.cctor` (`GetOffsetOfInstanceIDInCPlusPlusObject == 8`, verified via `static_assert` on `NativeAssetObject`).
   - Loaded real `naninovel/typecache` (`class_id=49`, `TextAsset`, `19,642` bytes) from `resources.assets` via `AssetDatabase` + `UnityObjectBridge` + `m_CachedPtr` + `TextAsset::get_bytes_Injected` returning a real `byte[]`.
   - Deserialized `Naninovel.EngineTypes` (`19,639` bytes after UTF-8 BOM strip, 10 `string[]` fields) via `UnityEngine.JsonUtility::FromJsonInternal` + `create_object_from_type` (running `.ctor`).
   - Cleared `Naninovel.Engine::.cctor`, `Naninovel.TypeCache::Load`, and `EngineConfiguration` (`ScriptableObject::CreateScriptableObjectInstanceFromType`).
   - **`Naninovel.RuntimeInitializer::OnApplicationLoaded` returned `status=0` (`icall_invokes=11`)** and entered `AudioConfiguration` + `Awaitable` async initialization.
5. **Incremental GC**:
   - `collect_garbage(full=1)` via `leanclr_gc_begin` / `leanclr_gc_step` completed cleanly.

## Next Unresolved Continuation

- After `OnApplicationLoaded` returns `status=0`, Naninovel's async continuation runs on a `ThreadPool` worker and throws `System.NotSupportedException` (triggered by the next unimplemented `UnityEngine` icall or main-thread `SynchronizationContext` pump). Next step: add a single-threaded `UnitySynchronizationContext` / `Awaitable` pump + deserialize `ScriptableObject` (`class_id=114`) configs (`EngineConfiguration`, `AudioConfiguration`, etc.) and catch unhandled worker exceptions cleanly.
