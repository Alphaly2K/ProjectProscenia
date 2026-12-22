# Proscenia Agent Instructions

These rules are **hard project constraints**. Every change by an AI agent or human contributor must obey them. Read `CONSTRAINTS.md` before modifying architecture, dependencies, or script/engine boundaries.

## Mandatory Constraints

1. **Strict Script ↔ Engine Decoupling (C11 ABI Boundary)**
   - `include/proscenia/script_abi/proscenia_script_host.h` is the **sole** contract between the engine and any scripting backend (`LeanCLR`, `Mono`, `CoreCLR`, `Blink/IL2CPP`, `Mock`).
   - It must remain valid **pure C11** (verified by `tests/test_c_abi_header.c`).
   - `proscenia_engine` MUST NOT include any scripting VM header or link any concrete backend target.
   - `proscenia_backend_*` targets MUST link only `proscenia_script_abi` (never `proscenia_engine`). All object identity crosses the boundary via opaque handles (`uint64_t`), never raw VM pointers or C++ types.
   - Keep `render` and `audio` behind abstract interfaces (`RenderBackend`, `AudioBackend`) so Metal / Vulkan / Null / AVAudioEngine / miniaudio remain swappable.

2. **No-JIT First (iOS App Store Compatibility)**
   - Default runtime paths MUST work without runtime code generation (`RWX`, `MAP_JIT`, `mprotect(PROT_EXEC)`).
   - Never assume JIT availability in core, assets, script ABI, or engine modules.
   - Script backend config defaults to `forbid_jit = 1`; backends unable to satisfy no-JIT must return `PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN`.

3. **Compliance & Source Traceability (Wine-Style Policy)**
   - **Never** add, vendor, link, or copy Unity proprietary binaries (`UnityFramework`, `UnityPlayer.*`, `unity default resources`, official `UnityEngine.*.dll`, etc.).
   - **Never** actively consult, copy, translate, or quote `UnityCsReference` (Unity Reference Only License) or decompiled Unity Player binaries.
   - Because AI training data may reflect public APIs, always drive compatibility behavior from **public documentation and black-box tests** (synthetic fixtures or self-built minimal test projects). Record the behavioral basis and test reference in comments or commit messages so every implementation decision stays traceable.
   - Every third-party library or code snippet added to this repository MUST be recorded in `THIRD_PARTY_NOTICES.md` with exact version, source URL, and full license text (do not omit ISC/MIT/BSD notices such as Blink's ISC notice if ever integrated).

4. **Cross-Version & Platform Neutrality**
   - Do not hardcode a single Unity version's binary layout inside `proscenia_engine`. Version-specific asset parsing belongs under `src/assets/` behind explicit format/version checks (`UnityVersion`, `SerializedFile` format version, TypeTree metadata).
   - Core modules target portable C++20 (and C11 for `script_abi`), compiling cleanly with warnings treated seriously on macOS/iOS/Android/Linux.

5. **Verification Discipline**
   - Keep changes minimal and covered by `ctest`.
   - Before declaring a change complete, build and run `cmake --build build && ctest --test-dir build --output-on-failure`.
