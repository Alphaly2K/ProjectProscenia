# Script Backend PoC Checklist: LeanCLR vs Mono (FullAOT + Interpreter)

Both candidates must plug strictly behind `include/proscenia/script_abi/proscenia_script_host.h` with `forbid_jit = 1`.

## Required Checks Before Locking Default Mono-Line Backend

1. **No-JIT Enforcement**
   - Builds and runs on iOS ARM64 device without `RWX`, `MAP_JIT`, or `mprotect(PROT_EXEC)`.
   - Returns `PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN` if configured otherwise when unsupported.

2. **Older Unity BCL Compatibility**
   - Loads managed assemblies from real Unity Mono builds targeting `.NET Framework 4.x`, `.NET Standard 2.0`, and `.NET Standard 2.1`.
   - Documents whether game-supplied `mscorlib.dll` / `System*.dll` must be swapped with runtime-matched BCL DLLs and verifies all required BCL internal calls resolve.

3. **BCL AOT Availability (Determines Real Speed)**
   - Verifies the open-source distribution provides a working AOT path for BCL + Proscenia `UnityEngine` compatibility assemblies (not interpreter-only execution for core libraries).
   - Measures pure numeric loop + string/JSON parsing + dictionary lookup against native C++ baseline.

4. **Reflection, Generics, and Popular Game Libraries**
   - `Newtonsoft.Json` (reflection + generic deserialization + attributes)
   - `MessagePack` / `LitJson`
   - `async`/`await`, `Task`, iterator state machines (coroutines)
   - `System.Linq` & nested value-type generics
   - `System.Linq.Expressions` (record pass/fail clearly)

5. **Threading, GC, and Handles**
   - Background worker thread calling `attach_current_thread` / `detach_current_thread`
   - Strong and weak `retain_handle` / `resolve_handle` / `release_handle` across forced `collect_garbage(1)`
   - Memory footprint & pause time under repeated allocations (prevents iOS Jetsam kills)

6. **P/Invoke & Reverse Callbacks**
   - Native library binding (`[DllImport]`) for future Purism Core / audio codecs
   - Managed-to-native delegate callback marshaling

7. **Traceability & Licensing**
   - Exact commit hash, license text, and transitive notices recorded in `THIRD_PARTY_NOTICES.md`.
