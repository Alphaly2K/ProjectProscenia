# LeanCLR (`mono-full`) PoC Results (macOS ARM64)

Date: 2026-12-21
Host: macOS ARM64, AppleClang `21.0.0`, CMake `4.4.3`, Ninja `1.13.2`
Upstream: `https://github.com/focus-creative-games/leanclr` branch `mono-full` commit `a448a57af98884d5706353ceb351b4ffe8efe32c` (built externally with `-DCMAKE_BUILD_TYPE=Release -DLEANCLR_HOST=NATIVE`, producing `2.7 MB` `libleanclr.a`).

## Verified Checks

1. **Strict ABI & Symbol Isolation**:
   - `libunitas_backend_leanclr.a` links only `unitas_script_abi` + `libleanclr.a`; `nm -u libunitas_backend_leanclr.a | grep -i 'unitas.*::'` returned empty (exit 1).
   - `libunitas_engine.a` has zero references to `leanclr`, `MTL`, `Metal`, or `objc_msgSend`.
   - Default build (`build/`) remains zero-dependency when `UNITAS_LEANCLR_DIR` is unset.
2. **No-JIT Enforcement**:
   - Initialized with `forbid_jit = true` (`UNITAS_SCRIPT_CAP_NO_JIT` advertised in `caps=0x7d`).
3. **Real Unity `6000.3.11f1` Win64 Mono Assemblies Loaded** (`AliceToPapaADV_1-0-0_Data/Managed`):
   - `mscorlib` — OK
   - `Newtonsoft.Json` — OK
   - `Assembly-CSharp` — OK
   - `Elringus.Naninovel.Runtime` — OK
   - `Live2D.Cubism` — OK
   - `DOTween` — OK
   - Both search orders (`managed_dir` first and LeanCLR `mono-4.5` BCL first) succeeded identically (`mscorlib.dll` sizes: LeanCLR `4,638,208` bytes vs game `4,632,064` bytes).
4. **Reflection Lookup**:
   - `Naninovel.RuntimeInitializer::OnApplicationLoaded` resolved with `status=0` (`UNITAS_SCRIPT_OK`).
5. **Incremental GC**:
   - `collect_garbage(full=1)` via `leanclr_gc_begin` / `leanclr_gc_step` completed cleanly.

## Known Gaps (Next Work Items)

- `lc_register_icall` currently stores callbacks locally and does not yet bridge to `leanclr_register_internal_call_func()`.
- `lc_create_object` returns `UNITAS_SCRIPT_ERR_UNSUPPORTED` until runtime object allocation / constructor dispatch is wired.
- `lc_find_method` ignores `param_count` overload disambiguation.
- Target-OS file I/O / Mono BCL parity and executing managed code (e.g., `Newtonsoft.Json` roundtrip + `Naninovel.RuntimeInitializer`) have not been exercised yet.
