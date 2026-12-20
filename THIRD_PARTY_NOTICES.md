# Third-Party Notices

This repository currently builds with **zero external third-party dependencies** (standard C11 / C++20 libraries only).

## Policy

Per `CONSTRAINTS.md`, every external library, copied algorithm, or reference asset added to `unitas` MUST be listed in this file in the same change with:

- Component name and exact version / commit
- Upstream repository URL
- SPDX license identifier
- Exact copyright notice and full license text (when required by the license, including MIT, Apache-2.0, BSD, and **ISC**).

## Candidate Dependencies (Not Yet Integrated)

| Component | Purpose | Expected License | Notes |
| --- | --- | --- | --- |
| LeanCLR | Optional C11-wrapped CLR backend (no-JIT AOT + Interpreter) | MIT | Evaluate per `docs/script_backend_poc_checklist.md` before vendoring |
| Mono | Optional C11-wrapped CLR backend (FullAOT + Interpreter) | MIT | Fallback / primary candidate if older Unity BCL compat requires it |
| AssetsTools.NET / classdata.tpk | Extended Unity TypeTree / AssetBundle schema | MIT | If integrated or used for offline schema export |
| HLSLcc / SPIRV-Cross | DXBC / SPIR-V → Metal MSL shader translation | MIT / Apache-2.0 | Check transitive notices (e.g., bstring) |
| bcdec / astc-encoder / etcpak | Texture decode & mobile transcode | MIT / Apache-2.0 / BSD-3-Clause | Unmodified or clearly marked patches |
| Purism Core | Live2D Cubism Core compatible native provider | MIT | Avoids redistributing closed-source Cubism Core |
| Blink | Optional future Win64 x86-64 interpreter backend for IL2CPP | ISC | **Must include full ISC copyright & permission notice** if ever added |
