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
  - Targets open-source `Unity-Technologies/mono` Boehm runtime (`libmonobdwgc-2.0.{dylib,so}` with Unity-Mono embedding hooks; helper [`tools/proscenia_unity_mono_build.sh`](../tools/proscenia_unity_mono_build.sh)) exclusively — no SGen fallback.
  - Uses `libffi` closures (`ffi_closure_alloc` → `mono_add_internal_call`) plus `mono_install_assembly_load_hook` to bind registered host icalls dynamically for transitively/lazily loaded assemblies, with enum unwrapping and `Vec2`/`Vec3`/`Vec4` float struct marshaling.
  - Verified by `mono_backend` CTest (`build` and `build-mac`, including real C callback `TestNs.Widget::Triple(14) == 42`).
- **Live `Aokana` (Unity `2018.2.19f1`, legacy `Mono/` layout) trial** on macOS ARM64 (`--frames=120 --skip-splash --silent --ignore-quit --perf-phases`; `SaveData/system.dat` and `Aokana_Data/system.dat` backed up, restored via `trap`, and verified identical with `cmp`):
  - **Initial upstream Homebrew `mono 6.14.1` probe** (before `Unity-Technologies/mono` cloned): Aborted (`exit=134`) in `mono_invoke_method` on reference-return `mono_object_unbox` assert. Upstream SGen support was subsequently removed per project decision to target `Unity-Technologies/mono` `libmonobdwgc-2.0` exclusively.
  - **LeanCLR baseline (`--backend=leanclr`, 120 frames)**: Completed all `120` frames (`elapsed_ms=2135`, `perf_boot=5784.71 ms`, `level0` `359` GameObjects, `ui_quads=278`, `ui_texts=11`, `buttons=64`, `assemblies=11`, `method_invokes=43,350`, `icall_invokes=69,412`, `cpu_mean=4.24 ms/f`, `fps_cpu=297.8`, `script_p50=2.99 ms`, `script_max=27.18 ms`, `wall_p50=16.61 ms`, `fps_wall=60.2`), with remaining `SysPause.get_isRunning` `NullReferenceException` warnings and `[QUIT] ignored via --ignore-quit`.

### 4. Open-Source `Unity-Technologies/mono` (`unity-2022.3-mbe`, `libmonobdwgc-2.0` Only) Build & Live `Aokana` Trial
- Built `Unity-Technologies/mono` branch **`unity-2022.3-mbe`** (`867b7106f74fbda1219fdbcfb62669e3137e7668`) with minimal submodules (`external/bdwgc` `8167f758c8`, `libatomic_ops` `7e44a3b8dc`, sparse `external/corefx` `5b4edb9b0a` `src/Native/`) on macOS ARM64 with **zero upstream C source edits** (scripted in [`tools/proscenia_unity_mono_build.sh`](../tools/proscenia_unity_mono_build.sh)):
  - Matches Unity's official `external/buildscripts/build.pl` Boehm-only flags: `--with-sgen=no --with-glib=embedded --with-mcs-docs=no --enable-boehm --with-gc=boehm --enable-no-threads-discovery=yes --enable-ignore-dynamic-loading=yes --enable-dont-register-main-static-data=yes --enable-thread-local-alloc=no --enable-unity-define=yes` (fixes the `GC_destroy_thread_local` worker-exit `SIGSEGV` seen before `--enable-thread-local-alloc=no`).
  - Required AppleClang/SDK flags: `-D__OBJC2__=1 -DMONO_DLL_EXPORT` + `-std=gnu23` for `libmonoruntime_la-icall.lo` + `-Wno-incompatible-function-pointer-types -Wno-int-conversion -Wno-implicit-function-declaration -Wno-incompatible-pointer-types`.
  - Verified exports: `libmonobdwgc-2.0.dylib` (symlink → `libmonoboehm-2.0.1.dylib`, no `libmonosgen-2.0.dylib` built) exports **`74`** `mono_unity_*` hooks and `mono_install_assembly_load_hook`.
- Fixes in `src/script_backends/mono/mono_backend.cpp` & `src/engine/bridge/bridge_icalls_core.cpp`:
  - Guarded `mono_object_unbox` in `mono_invoke_method` so only primitive returns are unboxed.
  - Added `mono_install_assembly_load_hook` with snapshot-based `loaded_images` lookup and `recursive_mutex` `icall_mu` (prevents re-entrancy deadlock when `mono_class_get_method_from_name` triggers transitive assembly loads).
  - Registered non-`_Injected` `UnityEngine.DebugLogHandler::Internal_Log`.
  - Implemented full Unity serialization rules in `mono_get_serializable_fields`, `mono_set_field_list_or_array`, `mono_find_method` parent-class walk, `IntPtr`/`UIntPtr` & `InternalCall` overload filtering in the `libffi` icall bridge, `mono_object_to_string` exception diagnostics, and fixed `mono_set_field_data`/`mono_get_field_data` contracts (`proscenia_utf8_view_t*` for strings, boxed `proscenia_vm_object_t` handle for valuetypes).
  - Translated `GetComponentFastPath[_Injected]`'s `oneFurtherThanResultValue - 1` slot from opaque `proscenia_vm_object_t` handle back to raw `MonoObject*` (fixing the `SIGSEGV` inside `TMPro.TextMeshProUGUI:Awake` → `IsNativeObjectAlive`), and removed `mono_set_signal_chaining(1)` / `mono_set_crash_chaining(1)`.
  - Wired `mono_dllmap_insert` → `__Internal` P/Invoke shims (`ENABLE_EXPORTS ON` on `proscenia_player`) for `kernel32`, `user32`, `aokanaproc` (`InitAspect`, `MovePointerPos`, `decodewebp` incl. `out==NULL` dimension probing, `opdec_*`), `WebP`, and **pure-C Steamworks provider** (`proscenia_mono_set_steamworks_provider`, 26 `ISteamClient_GetISteam*` getters, per-function `__Internal` overrides registered before the DLL-wide `libsteam_api.dylib` fallback so `mono_dllmap_lookup_list` routes bridged exports first), plus registered the last 2 missing icalls (`UnityEngine.Mesh::PrintErrorCantAccessChannel`, `UnityEngine.SortingLayer::GetLayerValueFromID`).
  - Fixed 3 additional Mono-specific parity bugs uncovered under live Steamworks execution:
    1. Removed erroneous `safe_init_object` (`.ctor()`) inside `mono_create_object` (kept in `mono_create_object_from_type`, matching LeanCLR), bringing frame-1 icall counts into exact 1:1 parity (`Internal_CreateGameObject` `566 vs 566`).
    2. Interned reference-type fields (`CLASS`/`OBJECT`/`STRING`/`SZARRAY`/`GENERICINST`) as opaque `proscenia_vm_object_t` handles in `mono_get_field_ptr` and `mono_get_field_bytes` (fixing missing `m_Sprite`/`m_Texture`/`m_fontAsset`/`m_Material` live reads).
    3. Handled `I1`/`U1`/`I2`/`U2`/`CHAR` unboxing in `mono_invoke_method` (fixing `String.get_Chars` returning handle IDs as CJK codepoints).
- **Live `Aokana` Steamworks Verification (`libmonobdwgc-2.0.dylib` vs `LeanCLR`, real `libsteam_api.dylib` SDK `1.61+`, `PROSCENIA_STEAM_APP_ID=1044620`, no `--ignore-quit`; both `system.dat` files restored via `trap` and verified with `cmp`)**:
  - **0 warnings, 0 errors, 0 exceptions, 0 quits, 0 missing icalls**, full notice → title → opening story progression with Opus voice/BGM streaming (`audio_plays=7`, `audio_voices=7`).
  - **Stage A — Notice screen (`120f`, `--dump-frame=119`)**: **Byte-identical PNG** (`SHA-256: 8e1fffe5952d7e8f81fa30de1b6efd6b64701885a569d7a2f8304713d99a1230`, `212 KB`, `tex_uploaded=27/27`). `perf_boot=888.62 ms` (`mono`) vs `1,400.90 ms` (`leanclr`, **1.58x faster**); `script_p50=1.74 ms` vs `2.59 ms` (**1.49x faster**); `render_p50=0.20 ms` vs `0.72 ms`.
  - **Stage B — Title screen + Opening story (`1,250f`, clicking Start `btnNew` and advancing 2 dialogue lines)**:
    - Verified visually on `libmonobdwgc-2.0.dylib`: title screen (`开始游戏 / 载入 / 系统设置 / 鉴赏 / 退出` + `1.22 (R18+PE)`), opening line 1 (`女孩`: `「……我差不多该走了」`), and opening line 2 (`男孩`: `「嗯，那你保重」`), with `ui_quads=18`, `ui_texts=2`, `buttons=13`, `tex_uploaded=54` (`mono`) vs `53` (`leanclr`).
    - Equal-work metrics (`method_invokes` `94,309` vs `91,303`, `icall_invokes` `225,875` vs `218,997`):
      - `perf_boot`: **`1,024.47 ms`** (`mono`) vs `1,274.52 ms` (`leanclr`) — **1.24x faster**
      - `elapsed_ms`: **`22,547 ms`** (`mono`) vs `23,550 ms` (`leanclr`)
      - `cpu_mean`: **`2.42 ms/f`** (`mono`) vs `4.50 ms/f` (`leanclr`) — **1.86x faster**
      - `cpu_p95`: **`3.98 ms`** (`mono`) vs `12.76 ms` (`leanclr`) — **3.21x faster**
      - `script_max`: **`187.45 ms`** (`mono`) vs `454.42 ms` (`leanclr`) — **2.42x faster**
      - `script_p50`: `0.87 ms` (`mono`) vs `0.85 ms` (`leanclr`); `wall_p50`: `16.67 ms` (`60.0 fps`).
  - **Stage C — Secondary UI flows (`libmonobdwgc-2.0.dylib`, all `exit=0`, 0 warnings/errors/exceptions)**:
    - **Settings (`btnConfig`, `900f`)**: `ui_quads=37`, `buttons=25`, `tex_uploaded=45` — `SYSTEM SETTINGS` tabs, radios, and `简体中文` selection render crisply.
    - **Load (`btnLoad`, `900f`)**: `ui_quads=24`, `buttons=21`, `tex_uploaded=49` — 8-slot load grid and pagination bar render cleanly.
    - **Gallery popup (`btnExtra`, `900f`)**: `ui_quads=32`, `buttons=9`, `tex_uploaded=45` — `鉴赏模式` / `CG鉴赏` / `语音书签` popup renders crisply.
    - **Story → Voice Bookmark (`btn_vbmnew`, `1,340f`) & Save (`btn_save`, `1,340f`)**: voice bookmark toast `Saved voice bookmark #1` and 8-slot save grid (`buttons=21`, `tex_uploaded=62`) both render cleanly.
    - **Symbol isolation**: `libproscenia_engine.a` has zero Mono VM references; `libproscenia_backend_mono.a` has zero engine/SGen references.
