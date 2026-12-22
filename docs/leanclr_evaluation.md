# LeanCLR (`mono-full`) Evaluation

Evaluated directly against upstream repository metadata and docs on 2026-12-20:
- Repository: `https://github.com/focus-creative-games/leanclr`
- License: **MIT** (`spdx_id: MIT`)
- Repo size: ~49.6 MB (`size_kb: 49587`), last pushed `2026-12-19`
- Branches: `mono-minimal`, **`mono-full`**, `coreclr-minimal`, `coreclr-full`

## Why `mono-full` Fits `proscenia` Better Than Raw Mono (or HybridCLR)

1. **Zero Unity / `libil2cpp` coupling**: Pure C++17 VM implementing its own metadata, interpreter, GC, and LeanAOT runtime.
2. **Exact BCL match**: `mono-full` targets Mono BCL (`mscorlib` / `mono-4.5`), aligning with Unity Mono Windows builds (`v4.0.30319`, e.g., `6000.3.11f1` test game with 153 DLLs).
3. **No-JIT AOT + Interpreter**: Both interpreted IL and LeanAOT-generated C++ coexist without runtime code generation (`forbid_jit = 1` compatible with iOS App Store).
4. **Incremental GC & Cooperative Multithreading**:
   - `leanclr_attach_thread()` / `leanclr_detach_thread()`
   - `leanclr_leave_execution()` / `leanclr_enter_execution()`
   - `leanclr_gc_begin(scratch_limit_bytes)` / `leanclr_gc_step(time_budget_ns, work_budget)` / `leanclr_gc_stats(...)` (ideal for soft frame-time budgets on iOS 60 fps!)
5. **1-to-1 C API mapping onto `proscenia_script_host.h`**:

| `proscenia_script_host.h` | `leanclr.h` (`mono-full`) |
| --- | --- |
| `init` / `shutdown` | `leanclr_initialize_runtime()` / `leanclr_shutdown_runtime()` |
| `attach_current_thread` / `detach_current_thread` | `leanclr_attach_thread()` / `leanclr_detach_thread()` |
| `retain_handle` / `resolve_handle` / `release_handle` | `leanclr_retain_object()` / `leanclr_handle_target()` / `leanclr_release_handle()` |
| `register_icall` | `leanclr_register_internal_call_func()` (plus `leanclr_register_pinvoke_func()` for Purism Core) |
| `load_assembly_file` | `leanclr_load_assembly()` |
| `find_class` | `leanclr_get_class_by_name()` |
| `invoke_method` | `leanclr_invoke_with_buffer()` |
| `collect_garbage` | `leanclr_gc_begin()` / `leanclr_gc_step()` |

## Upstream Caveats Requiring Real-Device Validation

- **Target-OS Mono BCL**: Upstream docs note the repo ships Windows Mono assemblies; Unix/macOS/iOS file I/O uses different native imports, so we must pair target-platform Mono BCL assemblies (or supply a `CUSTOM` host service provider via `LEANCLR_HOST=CUSTOM`).
- **macOS / iOS CI gap**: Upstream native CI currently covers Windows x64, Linux x64, and Linux ARM64; macOS and iOS ARM64 compilation + tests must be validated locally (including cooperative safepoints and incremental GC).
- **Optional BTLS**: Mono Full requires a separate native library for TLS/HTTPS (via `libffi`); defer HTTPS/BTLS unless a target game needs it.
- **No dynamic restart**: Upstream states runtime restart is unsupported after shutdown — host `Runtime` must treat VM lifetime as process-scoped or pool domains carefully.

## Recommended Next Action

Keep `proscenia_script_host.h` untouched as the sole boundary, fetch `leanclr` (`mono-full` branch) when GitHub throughput allows (or via tarball), build with `-DLEANCLR_HOST=NATIVE` (or `CUSTOM`) on macOS, implement `src/script_backends/leanclr/` linking **only** `proscenia_script_abi` + `leanclr`, and run the remaining runtime checks from `docs/script_backend_poc_checklist.md` against `Newtonsoft.Json.dll` and `Elringus.Naninovel.Runtime.dll`.
